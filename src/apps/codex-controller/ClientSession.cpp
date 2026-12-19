/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-controller/ClientSession.h"

#include "ai/agent/Observation.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/MqttSource.h"
#include "ai/openai/codex/frontend/Observations.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"
#include "apps/codex-controller/Configuration.h"
#include "apps/codex-controller/Presenter.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>

namespace apps::codex_controller {

    namespace codex = ai::openai::codex;

    ClientSession::ClientSession(codex::frontend::CodexBridge& sdk,
                                 Presenter& presenter,
                                 const Configuration& configuration,
                                 std::function<void()> reconnect,
                                 std::function<void()> quit)
        : configuration_(configuration)
        , startup_(configuration.events() ? Startup::Enable : Startup::Done)
        , sdk_(sdk)
        , presenter_(presenter)
        , reconnect_(std::move(reconnect))
        , quit_(std::move(quit)) {
        sdk_.onRawJson([this](codex::protocol::AppServerDirection direction, const nlohmann::json& message) {
            if (direction == codex::protocol::AppServerDirection::FromAppServer) {
                if (configuration_.events() && codex::protocol::classifyJsonRpc(message) == codex::protocol::JsonRpcKind::Request) {
                    presenter_.error("Unattended server request refused without approval");
                } else {
                    presenter_.appServerMessage(message);
                }
            }
        });
        sdk_.onBridgeEvent([this](const nlohmann::json& message) {
            if (!sdk_.isController() || !sdk_.providerReady()) {
                ++grant_;
            }
            presenter_.bridgeEvent(message);
            if (starting()) {
                startup(message);
            }
        });
        if (starting()) {
            presenter_.setWatchEnabled(false);
        }
        sdk_.observations().onChange([this](const auto& status, const auto* observation) {
            auto report = eventReport();
            if (observation) {
                report["id"] = observation->id;
                report["receivedMs"] = observation->receivedMs;
                if (status.binding.policy == "display") {
                    report["observation"] = nlohmann::json::parse(observation->content);
                }
            }
            presenter_.bridgeEvent(report);
            if (startup_ == Startup::Enable) {
                if (status.state == "receiving") {
                    ready();
                } else if (status.state == "suspended") {
                    fail(status.reason);
                }
            }
        });
    }

    ClientSession::~ClientSession() {
        sdk_.observations().onChange({});
        sdk_.onRawJson({});
        sdk_.onBridgeEvent({});
    }

    void ClientSession::fail(std::string message) {
        presenter_.error(message);
        startup_ = Startup::Failed;
        quit_();
    }

    void ClientSession::ready() {
        const int fd = configuration_.readyDescriptor();
        if (fd != 0 && (fd < 3 || ::write(fd, "ready\n", 6) != 6)) {
            fail("cannot notify supervisor");
        } else {
            startup_ = startup_ == Startup::Pause ? Startup::Paused : Startup::Done;
        }
    }

    bool ClientSession::starting() const {
        return startup_ == Startup::Enable || startup_ == Startup::Pause || startup_ == Startup::Disarmed;
    }

    bool ClientSession::failed() const {
        return startup_ == Startup::Failed;
    }

    void ClientSession::startup(const nlohmann::json& message) {
        if (message.value("kind", "") == "bridge.connection") {
            claiming_ = false;
        }
        if (sdk_.providerReady() && sdk_.isController()) {
            if (startup_ != Startup::Enable) {
                ready();
            } else if (!sdk_.observations().status().active()) {
                events("enable");
            }
        } else if (!sdk_.isController() && (sdk_.controllerConnectionId() || message.value("code", "") == "controller-claim-rejected")) {
            fail("another frontend owns controller authority");
        } else if (!claiming_ && !sdk_.isController() && message.value("kind", "") == "bridge.controller") {
            claiming_ = true;
            if (!sdk_.claimController()) {
                fail("controller claim refused");
            }
        }
    }

    nlohmann::json ClientSession::eventReport() const {
        const auto& status = sdk_.observations().status();
        const auto source = configuration_.source();
        const bool paused = startup_ == Startup::Pause || startup_ == Startup::Paused;
        const auto& b = status.binding;
        return {{"kind", "client.observations"},
                {"state", paused ? "suspended" : status.state},
                {"reason", paused ? "user" : status.reason},
                {"connected", sdk_.connectionId().has_value()},
                {"specialized", sdk_.observations().specialized()},
                {"controller", sdk_.isController()},
                {"providerReady", sdk_.providerReady()},
                {"conversation", b.conversation},
                {"server", source.server},
                {"topic", source.topic},
                {"waitMs", source.waitMs},
                {"retained", source.retained},
                {"policy", b.policy},
                {"maxBytes", b.maxBytes},
                {"maxAgeMs", b.maxAgeMs},
                {"intervalMs", b.intervalMs},
                {"accepted", status.accepted},
                {"stale", status.stale},
                {"dropped", status.dropped},
                {"refused", status.refused},
                {"uncertain", status.uncertain},
                {"timeouts", status.timeouts},
                {"deferred", status.deferred},
                {"inserted", status.inserted},
                {"started", status.started},
                {"completed", status.completed},
                {"failed", status.failed},
                {"interrupted", status.interrupted}};
    }

    void ClientSession::events(const std::string& action) {
        auto& observations = sdk_.observations();
        const auto& status = observations.status();
        const bool start = action == "enable" || (action == "resume" && (startup_ == Startup::Pause || startup_ == Startup::Paused));
        const bool available = sdk_.isController() && sdk_.providerReady();
        // Before the first binding only the configured startup intent can be paused.
        if (start || action == "disable") {
            if (starting()) {
                startup_ = start ? Startup::Enable : Startup::Disarmed;
            } else if (startup_ == Startup::Paused) {
                startup_ = Startup::Done;
            }
        } else if (action == "suspend" && startup_ == Startup::Enable) {
            startup_ = status.active() ? Startup::Disarmed : Startup::Pause;
        }
        if (start && !status.active() && (available || startup_ == Startup::Done)) {
            auto binding = configuration_.binding();
            std::string instructions, error;
            if (binding.conversation == "new") {
                if (!status.binding.conversation.empty() && status.binding.conversation != "new") {
                    binding.conversation = status.binding.conversation;
                } else {
                    instructions = configuration_.instructions(error);
                }
            }
            if (error.empty()) {
                observations.enable(std::move(binding), configuration_.source().reception(), std::move(instructions));
            } else if (starting()) {
                fail(error);
            } else {
                presenter_.error(error);
            }
        } else if (action == "disable") {
            observations.disable();
        } else if (action == "suspend") {
            observations.suspend();
        } else if (action == "resume" && !start) {
            observations.resume();
        } else {
            presenter_.bridgeEvent(eventReport());
        }
        if (available && starting() && startup_ != Startup::Enable) {
            ready();
        }
    }

    void ClientSession::execute(ParsedCommand command) {
        std::visit(
            [this]<typename Command>(Command&& value) {
                using T = std::remove_cvref_t<Command>;
                if constexpr (std::is_same_v<T, HelpCommand>) {
                    presenter_.localMessage(CommandParser::helpText());
                } else if constexpr (std::is_same_v<T, QuitCommand>) {
                    quit_();
                } else if constexpr (std::is_same_v<T, ReconnectCommand>) {
                    reconnect_();
                } else if constexpr (std::is_same_v<T, EventsCommand>) {
                    events(value.action);
                } else if constexpr (std::is_same_v<T, WatchCommand>) {
                    presenter_.setWatchEnabled(value.enabled);
                    presenter_.localMessage(value.enabled ? "watch on" : "watch off");
                } else if constexpr (std::is_same_v<T, SnapshotCommand>) {
                    presenter_.localMessage("snapshot is a transient fresh thread/list query");
                    sdk_.threadList(codex::generated::v2::ThreadListParams(nlohmann::json::object()), [this](auto& response) {
                        this->reportError(response);
                    });
                } else if constexpr (std::is_same_v<T, ReplayCommand>) {
                    static_cast<void>(value.sequence);
                    presenter_.error("replay is unavailable because codex-bridge retains no event log");
                } else if constexpr (std::is_same_v<T, ControllerAcquireCommand>) {
                    if (!sdk_.claimController()) {
                        presenter_.error("controller claim could not be sent");
                    }
                } else if constexpr (std::is_same_v<T, ControllerReleaseCommand>) {
                    if (!sdk_.releaseController()) {
                        presenter_.error("controller release could not be sent");
                    }
                } else if constexpr (std::is_same_v<T, ThreadListCommand>) {
                    sdk_.threadList(value.parameters, [this](auto& response) {
                        this->reportError(response);
                    });
                } else if constexpr (std::is_same_v<T, SkillsCommand>) {
                    skills(std::move(value.cwd), {});
                } else if constexpr (std::is_same_v<T, ThreadResumeCommand>) {
                    sdk_.threadResume(value.parameters, [this](auto& response) {
                        this->reportError(response);
                    });
                } else if constexpr (std::is_same_v<T, ThreadReadCommand>) {
                    sdk_.threadRead(value.parameters, [this](auto& response) {
                        this->reportError(response);
                    });
                } else if constexpr (std::is_same_v<T, TurnInterruptCommand>) {
                    sdk_.turnInterrupt(value.parameters, [this](auto& response) {
                        this->reportError(response);
                    });
                } else if constexpr (std::is_same_v<T, RawCommand>) {
                    if (!sdk_.sendRawJson(value.message)) {
                        presenter_.error("raw app-server message was rejected");
                    }
                } else if constexpr (std::is_same_v<T, PromptCommand>) {
                    prompt(std::move(value));
                } else if constexpr (std::is_same_v<T, CommandParseError>) {
                    presenter_.error(value.message);
                }
            },
            std::move(command));
    }

    void ClientSession::reportSdkError(std::string message) {
        presenter_.error(message);
    }

    bool ClientSession::current(std::uint64_t grant) {
        const bool valid = grant == grant_ && sdk_.isController() && sdk_.providerReady();
        if (!valid) {
            presenter_.error("operation cancelled, provider or controller grant unavailable");
        }
        return valid;
    }

    void ClientSession::prompt(PromptCommand command) {
        std::string failure;
        if (command.threadId.empty()) {
            auto text = configuration_.instructions(failure);
            if (!text.empty()) {
                command.options["developerInstructions"] = std::move(text);
            }
        }
        if (!failure.empty()) {
            presenter_.error(failure);
        } else if (command.skill.empty()) {
            submit(std::move(command));
        } else if (current(grant_)) {
            if (command.threadId.empty()) {
                auto cwd = command.options.value("cwd", "");
                skills(std::move(cwd), std::move(command));
            } else {
                codex::generated::v2::ThreadReadParams params(nlohmann::json{{"threadId", command.threadId}});
                sdk_.threadRead(params, [this, grant = grant_, command = std::move(command)](auto& reply) mutable {
                    if (!reply) {
                        reportError(reply);
                    } else if (current(grant)) {
                        const auto thread = reply.thread();
                        const auto cwd = thread.cwd().getPayload();
                        if (thread.id() == command.threadId && cwd.is_string() && cwd != "") {
                            skills(cwd, std::move(command));
                        } else {
                            presenter_.error("thread workspace unavailable");
                        }
                    }
                });
            }
        }
    }

    void ClientSession::skills(std::string cwd, PromptCommand command) {
        using List = codex::generated::client_requests::SkillsList;
        auto params = nlohmann::json::object();
        if (!cwd.empty()) {
            params["cwds"] = {cwd};
        }
        sdk_.request<List>(
            List::Params(std::move(params)), [this, grant = grant_, cwd, command = std::move(command)](List::Response& reply) mutable {
                if (!reply) {
                    reportError(reply);
                } else {
                    std::string path, workspace, failure;
                    try {
                        const auto& data = reply.getPayload().at("data");
                        const auto& entry = data.at(0);
                        workspace = entry.at("cwd").get<std::string>();
                        if (data.size() != 1 || workspace.empty() || (!cwd.empty() && workspace != cwd) || !entry.at("skills").is_array() ||
                            !entry.at("errors").is_array() || !entry.at("errors").empty()) {
                            failure = "skill discovery failed for the requested workspace";
                        } else if (!command.skill.empty()) {
                            const nlohmann::json* selected = nullptr;
                            for (const auto& skill : entry.at("skills")) {
                                if (skill.at("name") == command.skill) {
                                    if (selected) {
                                        failure = "ambiguous skill name";
                                    }
                                    selected = &skill;
                                }
                            }
                            if (!selected) {
                                failure = "skill not found";
                            } else if (failure.empty()) {
                                if (!selected->at("enabled").get<bool>()) {
                                    failure = "skill disabled";
                                } else {
                                    path = selected->at("path").get<std::string>();
                                    if (path.empty()) {
                                        failure = "skill path missing";
                                    }
                                }
                            }
                        }
                    } catch (const nlohmann::json::exception&) {
                        failure = "invalid skill discovery response";
                    }
                    if (!failure.empty()) {
                        presenter_.error(failure);
                    } else if (!command.skill.empty() && current(grant)) {
                        submit(std::move(command), std::move(path), std::move(workspace));
                    }
                }
            });
    }

    void ClientSession::submit(PromptCommand command, std::string path, std::string workspace) {
        nlohmann::json input = nlohmann::json::array();
        if (!command.prompt.empty()) {
            if (!command.skill.empty()) {
                command.prompt = "$" + command.skill + " " + command.prompt;
            }
            input.push_back({{"type", "text"}, {"text", std::move(command.prompt)}});
            if (!command.skill.empty()) {
                input.push_back({{"type", "skill"}, {"name", command.skill}, {"path", std::move(path)}});
            }
        }
        auto turn = [this, input = std::move(input)](const std::string& id) {
            if (!input.empty()) {
                codex::generated::v2::TurnStartParams params({{"threadId", id}, {"input", input}});
                sdk_.turnStart(params, [this](auto& reply) {
                    reportError(reply);
                });
            }
        };
        if (command.threadId.empty()) {
            codex::generated::v2::ThreadStartParams params(std::move(command.options));
            sdk_.threadStart(params, [this, grant = grant_, turn = std::move(turn), workspace = std::move(workspace)](auto& reply) {
                if (!reply) {
                    presenter_.error("thread/start failed, verify the outcome before retrying");
                } else if (const auto id = reply.thread().id(); !id || id->empty()) {
                    presenter_.error("thread/start response omitted thread id");
                } else if (!workspace.empty() && reply.thread().cwd().getPayload() != workspace) {
                    presenter_.error("created thread workspace differs from skill discovery, prompt withheld");
                } else if (current(grant)) {
                    turn(*id);
                }
            });
        } else {
            turn(command.threadId);
        }
    }

} // namespace apps::codex_controller
