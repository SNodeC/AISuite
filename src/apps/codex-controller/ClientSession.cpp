/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-controller/ClientSession.h"

#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"
#include "apps/codex-controller/Configuration.h"
#include "apps/codex-controller/Presenter.h"

#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <type_traits>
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
        , sdk_(sdk)
        , presenter_(presenter)
        , reconnect_(std::move(reconnect))
        , quit_(std::move(quit)) {
        sdk_.onRawJson([this](codex::protocol::AppServerDirection direction, const nlohmann::json& message) {
            if (direction == codex::protocol::AppServerDirection::FromAppServer) {
                presenter_.appServerMessage(message);
            }
        });
        sdk_.onBridgeEvent([this](const nlohmann::json& message) {
            if (!sdk_.isController() || !sdk_.providerReady()) {
                ++grant_;
            }
            presenter_.bridgeEvent(message);
        });
    }

    ClientSession::~ClientSession() {
        sdk_.onRawJson({});
        sdk_.onBridgeEvent({});
    }

    void ClientSession::fail(std::string message) {
        presenter_.error(message);
        failed_ = true;
        quit_();
    }

    bool ClientSession::failed() const {
        return failed_;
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
