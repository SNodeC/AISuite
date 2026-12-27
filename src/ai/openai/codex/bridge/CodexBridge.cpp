/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/bridge/CodexBridge.h"

#include "ai/openai/codex/bridge/Endpoint.h"

#include <algorithm>
#include <array>
#include <iostream>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ai::openai::codex::bridge {

    CodexBridge::CodexBridge(CodexBridgeOptions options)
        : options_(options) {
    }

    void CodexBridge::setAppServer(AppServerEndpoint* appServer) {
        if (appServer != nullptr && appServer_ != nullptr && appServer_ != appServer) {
            throw std::logic_error("CodexBridge already has an app-server endpoint");
        }
        appServer_ = appServer;
    }

    std::string CodexBridge::registerFrontend(FrontendEndpoint& frontend) {
        if (frontends_.size() >= options_.maximumFrontends) {
            return {};
        }
        const std::string id = "frontend-" + std::to_string(nextConnectionNumber_++);
        frontends_.emplace(id, FrontendRecord{&frontend, {}});
        if (!options_.sharedControl && options_.firstFrontendBecomesController && !controller_) {
            controller_ = id;
        }

        sendTo(id, protocol::connectionEvent("opened", id, role(id), nextSequence()));
        const std::string_view providerState =
            appServerReady_ ? "ready"
                            : appServer_ != nullptr && appServer_->isConnected()
                                  ? "connected"
                                  : "disconnected";
        sendTo(id, protocol::providerEvent(providerState, providerGeneration_, nextSequence()));
        broadcastController();
        return id;
    }

    void CodexBridge::unregisterFrontend(std::string_view connectionId) {
        const auto removed = frontends_.extract(std::string(connectionId));
        if (removed) {
            const auto& id = removed.key();
            std::erase_if(frontendRequestOwners_, [&](const auto& entry) {
                return entry.second.connectionId == id;
            });
            std::erase_if(frontendRequestKeys_, [prefix = id + '\n'](const auto& entry) {
                return entry.first.starts_with(prefix);
            });
            if (controller_ == id) {
                controller_.reset();
                failFrontendServerRequests(id, "frontend disconnected before responding");
                broadcastController();
            } else if (!removed.mapped().autonomousThread.empty()) {
                broadcastController();
            }
        }
    }

    void CodexBridge::receiveFromFrontend(std::string_view connectionId, const nlohmann::json& message) {
        if (!frontends_.contains(std::string(connectionId))) {
            return;
        }
        if (!message.is_object() || !message.contains("kind") || !message["kind"].is_string()) {
            reject(connectionId, nlohmann::json::object(), -32600, "bridge message must be an object with a string kind");
            return;
        }

        const std::string kind = message["kind"].get<std::string>();
        if (kind == "appserver") {
            handleAppServerEnvelope(connectionId, message);
        } else if (kind == "bridge.controller") {
            handleControllerCommand(connectionId, message);
        } else {
            reject(connectionId, nlohmann::json::object(), -32600, "unsupported bridge message kind");
        }
    }

    void CodexBridge::receiveFromAppServer(const nlohmann::json& message) {
        const auto generation = providerGeneration_;
        if (rawHandler_) {
            try {
                rawHandler_(protocol::AppServerDirection::FromAppServer, message);
            } catch (...) {
                std::clog << "codex-bridge: raw provider callback failed\n";
            }
        }

        if (generation == providerGeneration_) {
            const auto kind = protocol::classifyJsonRpc(message);
            const auto id = protocol::jsonRpcIdKey(message);
            if (kind == protocol::JsonRpcKind::Response && id) {
                if (auto local = localRequests_.extract(*id)) {
                    if (const auto& handler = local.mapped().handler) {
                        try {
                            handler(message);
                        } catch (...) {
                            std::clog << "codex-bridge: local response callback failed\n";
                        }
                    }
                } else if (auto owner = frontendRequestOwners_.extract(*id)) {
                    const auto& request = owner.mapped();
                    frontendRequestKeys_.erase(request.frontendKey);
                    const auto frontend = frontends_.find(request.connectionId);
                    if (frontend != frontends_.end()) {
                        bool revoked = false;
                        if (request.createsThread && !message.contains("error")) {
                            const nlohmann::json::json_pointer path("/result/thread/id");
                            const auto thread = message.contains(path) && message.at(path).is_string() ? message.at(path).get<std::string>()
                                                                                                       : std::string{};
                            if (thread.empty() || thread == "new" || assigned(thread)) {
                                frontend->second.autonomousThread.clear();
                                revoked = true;
                            } else {
                                frontend->second.autonomousThread = thread;
                            }
                        }

                        auto envelope =
                            protocol::appServerEnvelope(request.connectionId, role(request.connectionId), nextSequence(), message);
                        envelope["payload"]["id"] = request.frontendId;
                        sendTo(request.connectionId, envelope);
                        if (revoked) {
                            broadcastController();
                        }
                    }
                } else {
                    emitDiagnostic("unmatched-appserver-response",
                                   "app-server response has no local or frontend request owner",
                                   std::nullopt,
                                   {{"id", message["id"]}});
                }
            } else if (kind == protocol::JsonRpcKind::Request && id) {
                const auto& method = message.at("method").get_ref<const std::string&>();
                if (appServerRequestOwners_.contains(*id)) {
                    sendToAppServer(protocol::jsonRpcError(message["id"], -32600, "duplicate app-server request id"));
                    emitDiagnostic("duplicate-appserver-request-id",
                                   "app-server reused an outstanding server-request id",
                                   std::nullopt,
                                   {{"id", message["id"]}, {"method", method}});
                } else if (const auto local = serverRequestHandlers_.find(method); local != serverRequestHandlers_.end() && local->second) {
                    appServerRequestOwners_.emplace(*id, ServerRequestOwner{ServerRequestOwnerKind::LocalApplication, {}, message["id"]});
                    LocalEventHandler handler = local->second;
                    try {
                        handler(message);
                    } catch (...) {
                        std::clog << "codex-bridge: local server-request callback failed\n";
                        if (generation == providerGeneration_ && appServerRequestOwners_.erase(*id)) {
                            refuseServerRequest(message["id"], -32603, "local request handler failed");
                        }
                    }
                } else if (controller_) {
                    appServerRequestOwners_.emplace(*id, ServerRequestOwner{ServerRequestOwnerKind::Frontend, *controller_, message["id"]});
                    sendTo(*controller_, protocol::appServerEnvelope(*controller_, protocol::Role::Controller, nextSequence(), message));
                } else if (options_.sharedControl) {
                    refuseServerRequest(message["id"], -32601, "Unattended server request refused");
                } else {
                    refuseServerRequest(message["id"], -32010, "no handler or controller is available");
                    emitDiagnostic("appserver-request-without-handler",
                                   "app-server request cannot be delivered because no local handler or controller is available",
                                   std::nullopt,
                                   {{"id", message["id"]}, {"method", method}});
                }
            } else if (kind == protocol::JsonRpcKind::Notification) {
                const auto& method = message.at("method").get_ref<const std::string&>();
                if (method == "serverRequest/resolved") {
                    const auto params = message.find("params");
                    if (params != message.end() && params->is_object()) {
                        const auto requestId = params->find("requestId");
                        if (requestId != params->end() &&
                            (requestId->is_string() || requestId->is_number_integer() || requestId->is_number_unsigned())) {
                            appServerRequestOwners_.erase(requestId->dump());
                        }
                    }
                }
                const auto localHandler = serverNotificationHandlers_.find(method);
                if (localHandler != serverNotificationHandlers_.end() && localHandler->second) {
                    LocalEventHandler handler = localHandler->second;
                    try {
                        handler(message);
                    } catch (...) {
                        std::clog << "codex-bridge: local notification callback failed\n";
                    }
                }
                std::vector<std::string> ids;
                ids.reserve(frontends_.size());
                for (const auto& [connectionId, record] : frontends_) {
                    static_cast<void>(record);
                    ids.push_back(connectionId);
                }
                for (const std::string& connectionId : ids) {
                    const auto frontend = frontends_.find(connectionId);
                    if (generation == providerGeneration_ && frontend != frontends_.end()) {
                        sendTo(connectionId, protocol::appServerEnvelope(connectionId, role(connectionId), nextSequence(), message));
                    }
                }
            } else {
                emitDiagnostic("invalid-appserver-message", "app-server emitted an invalid JSON-RPC message", std::nullopt);
            }
        }
    }

    void CodexBridge::appServerConnected() {
        appServerReady_ = false;
        ++providerGeneration_;
        broadcast(protocol::providerEvent("connected", providerGeneration_, nextSequence()));
        emitDiagnostic(
            "appserver-connected", "app-server transport connected", std::nullopt, {{"providerGeneration", providerGeneration_}});
        if (providerLifecycleHandler_) {
            try {
                providerLifecycleHandler_(true);
            } catch (...) {
                std::clog << "codex-bridge: provider-connected callback failed\n";
            }
        }
    }

    void CodexBridge::appServerDisconnected(std::string_view reason) {
        appServerReady_ = false;
        appServerRequestOwners_.clear();
        failLocalRequests(reason);
        failFrontendRequests(reason);
        broadcast(protocol::providerEvent("disconnected", providerGeneration_, nextSequence(), reason));
        emitDiagnostic("appserver-disconnected",
                       "app-server transport disconnected",
                       std::nullopt,
                       {{"reason", reason}, {"providerGeneration", providerGeneration_}});
        if (providerLifecycleHandler_) {
            try {
                providerLifecycleHandler_(false);
            } catch (...) {
                std::clog << "codex-bridge: provider-disconnected callback failed\n";
            }
        }
    }

    void CodexBridge::setAppServerReady() {
        if (appServer_ == nullptr || !appServer_->isConnected() || appServerReady_) {
            return;
        }
        appServerReady_ = true;
        broadcast(protocol::providerEvent("ready", providerGeneration_, nextSequence()));
        emitDiagnostic("appserver-ready", "app-server session initialized", std::nullopt, {{"providerGeneration", providerGeneration_}});
    }

    void CodexBridge::onProviderLifecycle(ProviderLifecycleHandler handler) {
        providerLifecycleHandler_ = std::move(handler);
    }

    bool CodexBridge::sendRawJson(const nlohmann::json& message) {
        const protocol::JsonRpcKind kind = protocol::classifyJsonRpc(message);
        const std::optional<std::string> id = protocol::jsonRpcIdKey(message);
        bool admitted = false;
        if (kind == protocol::JsonRpcKind::Request && id && !frontendRequestOwners_.contains(*id) &&
            localRequests_.try_emplace(*id, LocalRequest{message["id"], LocalResponseHandler{}}).second) {
            admitted = sendToAppServer(message);
            if (!admitted) {
                localRequests_.erase(*id);
            }
        } else if (kind == protocol::JsonRpcKind::Response && id) {
            const auto owner = appServerRequestOwners_.find(*id);
            admitted = owner != appServerRequestOwners_.end() && owner->second.kind == ServerRequestOwnerKind::LocalApplication &&
                       sendToAppServer(message, id);
        } else if (kind == protocol::JsonRpcKind::Notification) {
            admitted = sendToAppServer(message);
        }
        return admitted;
    }

    void CodexBridge::onRawJson(RawHandler handler) {
        rawHandler_ = std::move(handler);
    }

    std::optional<std::string> CodexBridge::controllerConnectionId() const {
        return controller_;
    }

    std::size_t CodexBridge::frontendCount() const noexcept {
        return frontends_.size();
    }

    std::uint64_t CodexBridge::providerGeneration() const noexcept {
        return providerGeneration_;
    }

    bool CodexBridge::appServerReady() const noexcept {
        return appServerReady_;
    }

    void CodexBridge::handleAppServerEnvelope(std::string_view connectionId, const nlohmann::json& message) {
        const auto payload = message.find("payload");
        if (payload == message.end()) {
            reject(connectionId, nlohmann::json::object(), -32600, "appserver envelope is missing payload");
            return;
        }
        const protocol::JsonRpcKind kind = protocol::classifyStrictJsonRpc(*payload);
        const std::optional<std::string> id = protocol::jsonRpcIdKey(*payload);
        if (kind == protocol::JsonRpcKind::Invalid) {
            reject(connectionId, *payload, -32600, "payload is not a valid JSON-RPC request, notification, or response");
            return;
        }

        if (kind == protocol::JsonRpcKind::Response) {
            const auto owner = id ? appServerRequestOwners_.find(*id) : appServerRequestOwners_.end();
            if (owner == appServerRequestOwners_.end() || owner->second.kind != ServerRequestOwnerKind::Frontend ||
                owner->second.frontendConnectionId != connectionId) {
                reject(connectionId, *payload, -32004, "response does not match a server request delivered to this frontend");
                return;
            }
            const auto generation = providerGeneration_;
            if (!sendToAppServer(*payload, id) && generation == providerGeneration_ && appServerRequestOwners_.contains(*id)) {
                reject(connectionId, *payload, -32005, "app-server transport rejected the response");
            }
            return;
        }

        const std::optional<std::string> method = protocol::jsonRpcMethod(*payload);
        if (method && (*method == "initialize" || *method == "initialized")) {
            reject(connectionId, *payload, -32003, "provider initialize handshake is owned by codex-bridge");
            return;
        }

        if (!mayForward(connectionId, *payload)) {
            reject(connectionId,
                   *payload,
                   -32001,
                   frontends_.at(std::string(connectionId)).autonomousThread.empty()
                       ? "observer is not allowed to send this app-server message"
                       : "request exceeds autonomous control");
            return;
        }
        if (appServer_ == nullptr || !appServer_->isConnected() || !appServerReady_) {
            reject(connectionId, *payload, -32002, "app-server session is not ready");
            return;
        }

        if (kind == protocol::JsonRpcKind::Request) {
            if (!id) {
                reject(connectionId, *payload, -32600, "frontend request is missing an id");
                return;
            }
            const std::string frontendKey = std::string(connectionId) + '\n' + id.value();
            if (frontendRequestKeys_.contains(frontendKey)) {
                reject(connectionId, *payload, -32600,
                       "frontend reused an outstanding request id");
                return;
            }
            nlohmann::json forwarded = *payload;
            const std::string upstreamId = nextFrontendRequestId(connectionId);
            const std::string upstreamKey = nlohmann::json(upstreamId).dump();
            frontendRequestOwners_.emplace(upstreamKey,
                                           FrontendRequest{std::string(connectionId),
                                                           (*payload)["id"],
                                                           frontendKey,
                                                           frontends_.at(std::string(connectionId)).autonomousThread == "new"});
            frontendRequestKeys_.emplace(frontendKey, upstreamKey);
            forwarded["id"] = upstreamId;
            if (!sendToAppServer(forwarded)) {
                frontendRequestOwners_.erase(upstreamKey);
                frontendRequestKeys_.erase(frontendKey);
                reject(connectionId, *payload, -32005, "app-server transport rejected the message");
            }
            return;
        }

        if (!sendToAppServer(*payload)) {
            reject(connectionId, *payload, -32005, "app-server transport rejected the message");
        }
    }

    void CodexBridge::handleControllerCommand(std::string_view connectionId, const nlohmann::json& message) {
        const auto field = [&](const char* name) {
            const auto it = message.find(name);
            return it != message.end() && it->is_string() ? it->get<std::string>() : std::string{};
        };
        const auto action = field("action");
        const std::string id(connectionId);
        auto& scope = frontends_.at(id).autonomousThread;
        const auto target = field("targetConnectionId");
        const auto thread = field("threadId");
        const bool interactive = controller_ == id;
        std::string error;

        if (action == "claimAutonomous" && options_.sharedControl) {
            if (interactive || !scope.empty() || thread.empty() || (thread != "new" && assigned(thread))) {
                error = "autonomous control requires an observer and an available conversation";
            } else {
                scope = thread;
            }
        } else if (action == "claim") {
            if (!scope.empty() || (controller_ && !interactive)) {
                error = scope.empty() ? "another frontend is already controller" : "release autonomous control first";
            } else {
                controller_ = id;
            }
        } else if (action == "release" && !scope.empty()) {
            if (scope == "new" && creating(id)) {
                error = "wait for conversation creation before releasing control";
            } else {
                scope.clear();
            }
        } else if (action == "release" || action == "transfer") {
            if (!interactive) {
                error = "only the controller may hand over control";
            } else if (std::ranges::any_of(appServerRequestOwners_, [&](const auto& entry) {
                           return entry.second.frontendConnectionId == id;
                       })) {
                error = "Please answer the pending app-server requests before handing over control.";
            } else if (action == "release") {
                controller_.reset();
            } else if (frontends_.contains(target) && frontends_.at(target).autonomousThread.empty()) {
                controller_ = target;
            } else {
                error = frontends_.contains(target) ? "target holds autonomous control" : "target frontend does not exist";
            }
        } else {
            error = "unsupported controller command";
        }

        if (error.empty()) {
            broadcastController();
        } else if (action == "claim" || action == "claimAutonomous") {
            emitDiagnostic("controller-claim-rejected",
                           error,
                           id,
                           controller_ ? nlohmann::json{{"controllerConnectionId", *controller_}} : nlohmann::json::object());
        } else if (action == "release" || action == "transfer") {
            emitDiagnostic("controller-" + action + "-rejected", error, id, {{"targetConnectionId", target}});
        } else {
            emitDiagnostic("controller-command-invalid", error, id);
        }
    }

    namespace {
        bool observationOutput(const nlohmann::json& output, bool context) {
            return output.size() == (context ? 4U : 3U) && output.contains("namespace") && output.at("namespace").is_string() &&
                   output.contains("name") && output.at("name").is_string() && output.contains("output") &&
                   output.at("output").is_string() &&
                   (!context || (output.contains("type") && output.at("type") == "function_call_output"));
        }
    } // namespace

    bool CodexBridge::mayForward(std::string_view connectionId, const nlohmann::json& payload) const {
        const auto& thread = frontends_.at(std::string(connectionId)).autonomousThread;
        bool allowed = controller_ == connectionId;
        if (!allowed && protocol::classifyJsonRpc(payload) == protocol::JsonRpcKind::Request) {
            const auto& method = payload.at("method").get_ref<const std::string&>();
            const auto params = payload.find("params");
            if (thread.empty()) {
                allowed = options_.observersMayRead && observerMethodIsReadOnly(method);
            } else if (params != payload.end() && params->is_object()) {
                const auto& p = *params;
                if (thread == "new") {
                    allowed = method == "thread/start" && p.contains("cwd") && p.at("cwd").is_string() &&
                              p.size() == 1U + p.contains("developerInstructions") &&
                              (!p.contains("developerInstructions") || p.at("developerInstructions").is_string()) &&
                              !creating(connectionId);
                } else if (p.contains("threadId") && p.at("threadId") == thread) {
                    if (method == "thread/read" || method == "thread/resume") {
                        allowed = p.size() == 1;
                    } else if (method == "turn/start") {
                        allowed = p.size() == 3 && p.contains("input") && p.at("input").is_array() && p.at("input").empty() &&
                                  p.contains("toolOutput") && observationOutput(p.at("toolOutput"), false);
                    } else if (method == "thread/inject_items" && p.size() == 2 && p.contains("items")) {
                        const auto& items = p.at("items");
                        allowed = items.is_array() && items.size() == 1 && observationOutput(items.front(), true);
                    }
                }
            }
        }

        return allowed;
    }

    bool CodexBridge::observerMethodIsReadOnly(std::string_view method) const {
        static constexpr std::array exactMethods{
            std::string_view{"account/bedrock/discover"},
            std::string_view{"account/read"},
            std::string_view{"account/rateLimits/read"},
            std::string_view{"account/usage/read"},
            std::string_view{"account/workspaceMessages/read"},
            std::string_view{"app/installed"},
            std::string_view{"app/list"},
            std::string_view{"app/read"},
            std::string_view{"collaborationMode/list"},
            std::string_view{"config/read"},
            std::string_view{"configRequirements/read"},
            std::string_view{"environment/status"},
            std::string_view{"experimentalFeature/list"},
            std::string_view{"externalAgentConfig/import/readHistories"},
            std::string_view{"fs/getMetadata"},
            std::string_view{"fs/readDirectory"},
            std::string_view{"fs/readFile"},
            std::string_view{"hooks/list"},
            std::string_view{"mcpServer/resource/read"},
            std::string_view{"mcpServerStatus/list"},
            std::string_view{"model/list"},
            std::string_view{"modelProvider/capabilities/read"},
            std::string_view{"permissionProfile/list"},
            std::string_view{"plugin/installed"},
            std::string_view{"plugin/list"},
            std::string_view{"plugin/read"},
            std::string_view{"plugin/search"},
            std::string_view{"plugin/share/list"},
            std::string_view{"plugin/skill/read"},
            std::string_view{"project/list"},
            std::string_view{"project/read"},
            std::string_view{"remoteControl/client/list"},
            std::string_view{"remoteControl/status/read"},
            std::string_view{"server/diagnostics"},
            std::string_view{"skills/list"},
            std::string_view{"thread/backgroundTerminals/list"},
            std::string_view{"thread/goal/get"},
            std::string_view{"thread/list"},
            std::string_view{"thread/loaded/list"},
            std::string_view{"thread/items/list"},
            std::string_view{"thread/queue/list"},
            std::string_view{"thread/read"},
            std::string_view{"thread/realtime/listVoices"},
            std::string_view{"thread/search"},
            std::string_view{"thread/searchOccurrences"},
            std::string_view{"thread/timeline/list"},
            std::string_view{"thread/turns/list"},
            std::string_view{"threadSection/list"},
            std::string_view{"userVerification/status"},
            std::string_view{"windowsSandbox/readiness"},
        };
        return std::ranges::find(exactMethods, method) != exactMethods.end();
    }

    void CodexBridge::reject(std::string_view connectionId, const nlohmann::json& payload, int code, std::string_view reason) {
        // A server response and a frontend request have independent ID spaces, even in transit.
        const auto frontend = frontends_.find(std::string(connectionId));
        if (frontend != frontends_.end() && protocol::jsonRpcIdKey(payload) &&
            protocol::classifyJsonRpc(payload) == protocol::JsonRpcKind::Request && !payload.contains("result") &&
            !payload.contains("error")) {
            sendTo(connectionId,
                   protocol::appServerEnvelope(
                       connectionId, role(frontend->first), nextSequence(), protocol::jsonRpcError(payload["id"], code, reason)));
        } else {
            nlohmann::json details{{"errorCode", code}};
            if (code == -32005 && protocol::classifyJsonRpc(payload) == protocol::JsonRpcKind::Response) {
                details["requestId"] = payload.at("id");
            }
            emitDiagnostic("frontend-message-rejected", reason, connectionId, std::move(details));
        }
    }

    void CodexBridge::emitDiagnostic(std::string_view code,
                                     std::string_view message,
                                     std::optional<std::string_view> connectionId,
                                     nlohmann::json details) {
        const nlohmann::json event = protocol::diagnosticEvent(code, message, connectionId, nextSequence(), std::move(details));
        if (connectionId) {
            sendTo(*connectionId, event);
        } else {
            broadcast(event);
        }
    }

    protocol::Role CodexBridge::role(const std::string& connectionId) const {
        return controller_ == connectionId                            ? protocol::Role::Controller
               : frontends_.at(connectionId).autonomousThread.empty() ? protocol::Role::Observer
                                                                      : protocol::Role::Autonomous;
    }

    bool CodexBridge::creating(std::string_view connectionId) const {
        return std::ranges::any_of(frontendRequestOwners_, [&](const auto& entry) {
            return entry.second.connectionId == connectionId && entry.second.createsThread;
        });
    }

    bool CodexBridge::assigned(std::string_view thread) const {
        return std::ranges::any_of(frontends_, [&](const auto& entry) {
            return entry.second.autonomousThread == thread;
        });
    }

    void CodexBridge::sendTo(std::string_view connectionId, const nlohmann::json& message) {
        const auto frontend = frontends_.find(std::string(connectionId));
        if (frontend == frontends_.end()) {
            return;
        }
        FrontendEndpoint* const endpoint = frontend->second.endpoint;
        if (!endpoint->send(message)) {
            const auto retained = frontends_.find(std::string(connectionId));
            if (retained != frontends_.end() && retained->second.endpoint == endpoint) {
                endpoint->close("outbound bridge message rejected");
            }
        }
    }

    void CodexBridge::broadcast(const nlohmann::json& message) {
        std::vector<std::string> connectionIds;
        connectionIds.reserve(frontends_.size());
        for (const auto& [connectionId, record] : frontends_) {
            static_cast<void>(record);
            connectionIds.push_back(connectionId);
        }
        for (const std::string& connectionId : connectionIds) {
            sendTo(connectionId, message);
        }
    }

    void CodexBridge::broadcastController() {
        const std::optional<std::string_view> id = controller_ ? std::optional<std::string_view>(*controller_) : std::nullopt;
        auto event = protocol::controllerEvent(id, nextSequence());
        if (options_.sharedControl) {
            auto ids = nlohmann::json::array();
            for (const auto& [connectionId, frontend] : frontends_) {
                if (!frontend.autonomousThread.empty()) {
                    ids.push_back(connectionId);
                }
            }
            event["autonomousConnectionIds"] = std::move(ids);
        }

        broadcast(event);
    }

    bool CodexBridge::sendToAppServer(const nlohmann::json& message, const std::optional<std::string>& answer) {
        const auto generation = providerGeneration_;
        const bool admitted = appServer_ && appServer_->isConnected() && appServer_->send(message);
        if (admitted && generation == providerGeneration_) {
            if (answer) {
                appServerRequestOwners_.erase(*answer);
            }
            if (rawHandler_) {
                try {
                    rawHandler_(protocol::AppServerDirection::ToAppServer, message);
                } catch (...) {
                    std::clog << "codex-bridge: raw outbound callback failed\n";
                }
            }
        }
        return admitted;
    }

    std::string CodexBridge::requestTyped(std::string_view method, std::optional<nlohmann::json> params, LocalResponseHandler handler) {
        const std::string id = nextLocalRequestId();
        nlohmann::json request{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
        if (params) {
            request["params"] = std::move(*params);
        }

        const nlohmann::json nativeId = id;
        const std::string key = nativeId.dump();
        localRequests_.emplace(key, LocalRequest{nativeId, std::move(handler)});
        if (!sendToAppServer(request)) {
            const auto pending = localRequests_.find(key);
            if (pending != localRequests_.end()) {
                LocalResponseHandler failed = std::move(pending->second.handler);
                const nlohmann::json failedId = pending->second.id;
                localRequests_.erase(pending);
                if (failed) {
                    try {
                        failed(protocol::jsonRpcError(
                            failedId, -32002,
                            "app-server transport is unavailable"));
                    } catch (...) {
                        std::clog << "codex-bridge: local send-failure callback failed\n";
                    }
                }
            }
        }
        return id;
    }

    bool CodexBridge::sendLocalNotification(std::string_view method, std::optional<nlohmann::json> params) {
        nlohmann::json notification{{"jsonrpc", "2.0"}, {"method", method}};
        if (params) {
            notification["params"] = std::move(*params);
        }
        return sendToAppServer(notification);
    }

    bool CodexBridge::sendServerResponse(const nlohmann::json& id, const nlohmann::json& result) {
        if (id.is_null()) {
            return false;
        }
        return sendRawJson({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
    }

    bool CodexBridge::sendServerError(const nlohmann::json& id, int code, std::string_view message, nlohmann::json data) {
        return id.is_null() ? false : sendRawJson(protocol::jsonRpcError(id, code, message, std::move(data)));
    }

    void CodexBridge::registerServerRequestHandler(std::string_view method, LocalEventHandler handler) {
        if (handler) {
            serverRequestHandlers_[std::string(method)] = std::move(handler);
        } else {
            serverRequestHandlers_.erase(std::string(method));
        }
    }

    void CodexBridge::registerServerNotificationHandler(std::string_view method, LocalEventHandler handler) {
        if (handler) {
            serverNotificationHandlers_[std::string(method)] = std::move(handler);
        } else {
            serverNotificationHandlers_.erase(std::string(method));
        }
    }

    void CodexBridge::refuseServerRequest(const nlohmann::json& id, int code, std::string_view reason) {
        const auto generation = providerGeneration_;
        if (!sendToAppServer(protocol::jsonRpcError(id, code, reason)) && generation == providerGeneration_ && appServer_ &&
            appServer_->isConnected()) {
            appServerDisconnected("unable to refuse unanswered app-server request");
        }
    }

    void CodexBridge::failFrontendServerRequests(std::string_view connectionId, std::string_view reason) {
        std::vector<std::string> failed;
        for (const auto& [key, owner] : appServerRequestOwners_) {
            if (owner.frontendConnectionId == connectionId) {
                failed.push_back(key);
            }
        }
        for (const auto& key : failed) {
            const auto owner = appServerRequestOwners_.find(key);
            if (owner != appServerRequestOwners_.end() && owner->second.frontendConnectionId == connectionId) {
                const auto request = appServerRequestOwners_.extract(owner);
                refuseServerRequest(request.mapped().id, -32011, reason);
            }
        }
    }

    void CodexBridge::failFrontendRequests(std::string_view reason) {
        auto requests = std::move(frontendRequestOwners_);
        frontendRequestOwners_.clear();
        frontendRequestKeys_.clear();
        for (const auto& [key, request] : requests) {
            static_cast<void>(key);
            const auto frontend = frontends_.find(request.connectionId);
            if (frontend != frontends_.end()) {
                sendTo(request.connectionId,
                       protocol::appServerEnvelope(request.connectionId,
                                                   role(request.connectionId),
                                                   nextSequence(),
                                                   protocol::jsonRpcError(request.frontendId, -32002, reason)));
            }
        }
    }

    void CodexBridge::failLocalRequests(std::string_view reason) {
        auto pending = std::move(localRequests_);
        localRequests_.clear();
        for (auto& [key, request] : pending) {
            static_cast<void>(key);
            if (request.handler) {
                try {
                    request.handler(protocol::jsonRpcError(request.id, -32002, reason));
                } catch (...) {
                    std::clog << "codex-bridge: local disconnect callback failed\n";
                }
            }
        }
    }

    std::uint64_t CodexBridge::nextSequence() noexcept {
        return ++sequence_;
    }

    std::string CodexBridge::nextLocalRequestId() {
        std::string id;
        do {
            id = "codex-local-" + std::to_string(providerGeneration_) + '-' + std::to_string(nextLocalRequestNumber_++);
        } while (localRequests_.contains(nlohmann::json(id).dump()) || frontendRequestOwners_.contains(nlohmann::json(id).dump()));
        return id;
    }

    std::string CodexBridge::nextFrontendRequestId(std::string_view connectionId) {
        std::string id;
        std::string key;
        do {
            id = "codex-remote-" + std::to_string(providerGeneration_) + '-' + std::string(connectionId) + '-' +
                 std::to_string(nextFrontendRequestNumber_++);
            key = nlohmann::json(id).dump();
        } while (frontendRequestOwners_.contains(key) || localRequests_.contains(key));
        return id;
    }

} // namespace ai::openai::codex::bridge
