/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-bridge-client/ClientSession.h"

#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"
#include "apps/codex-bridge-client/Configuration.h"
#include "apps/codex-bridge-client/Presenter.h"

#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <variant>

namespace apps::codex_bridge_client {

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
                    startupFailure(status.reason);
                }
            }
        });
    }

    ClientSession::~ClientSession() {
        sdk_.observations().onChange({});
        sdk_.onRawJson({});
        sdk_.onBridgeEvent({});
    }

    void ClientSession::startupFailure(std::string message) {
        presenter_.error(message);
        if (starting()) {
            startup_ = Startup::Failed;
            quit_();
        }
    }

    void ClientSession::ready() {
        const int fd = configuration_.readyDescriptor();
        if (fd != 0 && (fd < 3 || ::write(fd, "ready\n", 6) != 6)) {
            startupFailure("cannot notify supervisor");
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
            startupFailure("another frontend owns controller authority");
        } else if (!claiming_ && !sdk_.isController() && message.value("kind", "") == "bridge.controller") {
            claiming_ = true;
            if (!sdk_.claimController()) {
                startupFailure("controller claim refused");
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
            if (binding.conversation == "new" && !status.binding.conversation.empty()) {
                binding.conversation = status.binding.conversation;
            }
            observations.enable(std::move(binding), configuration_.source().reception());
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
                if constexpr (std::is_same_v<T, NoopCommand>) {
                    return;
                } else if constexpr (std::is_same_v<T, HelpCommand>) {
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
                    sdk_.threadList(codex::generated::v2::ThreadListParams(nlohmann::json::object()),
                                    [this](auto& response) { reportError(response); });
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
                    sdk_.threadList(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, ThreadStartCommand>) {
                    sdk_.threadStart(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, ThreadResumeCommand>) {
                    sdk_.threadResume(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, ThreadReadCommand>) {
                    sdk_.threadRead(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, TurnStartCommand>) {
                    sdk_.turnStart(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, TurnInterruptCommand>) {
                    sdk_.turnInterrupt(value.parameters, [this](auto& response) { reportError(response); });
                } else if constexpr (std::is_same_v<T, RawCommand>) {
                    if (!sdk_.sendRawJson(value.message)) {
                        presenter_.error("raw app-server message was rejected");
                    }
                } else if constexpr (std::is_same_v<T, NewCommand>) {
                    startNew(std::move(value));
                } else if constexpr (std::is_same_v<T, CommandParseError>) {
                    presenter_.error(value.message);
                }
            },
            std::move(command));
    }

    void ClientSession::reportSdkError(std::string message) {
        presenter_.error(message);
    }

    void ClientSession::startNew(NewCommand command) {
        sdk_.threadStart(command.options, [this, prompt = std::move(command.prompt)](auto& response) mutable {
            if (!response) {
                reportError(response);
                return;
            }
            const std::optional<std::string> threadId = response.thread().id();
            if (!threadId) {
                presenter_.error("thread/start response omitted thread id");
                return;
            }
            codex::generated::v2::TurnStartParams turn(
                {{"threadId", *threadId}, {"input", {{{"type", "text"}, {"text", std::move(prompt)}}}}});
            sdk_.turnStart(turn, [this](auto& turnResponse) { reportError(turnResponse); });
        });
    }

} // namespace apps::codex_bridge_client
