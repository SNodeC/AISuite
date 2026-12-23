/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/frontend/CodexBridge.h"

#include "ai/agent/Observation.h"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <map>
#include <utility>

namespace ai::openai::codex::frontend {

    namespace {
        // Reserve this ID space even after failPending has removed the callback.
        bool observationMessage(const nlohmann::json& message) {
            const auto id = message.find("id");
            return id != message.end() && id->is_string() && id->get_ref<const std::string&>().starts_with("observation:");
        }
    } // namespace

    Observations& CodexBridge::observations() {
        return observations_;
    }

    CodexBridge::CodexBridge(Sender sender, agent::ObservationClock::time_point (*now)())
        : observations_(*this, now) {
        setSender(std::move(sender));
    }

    void CodexBridge::setSender(Sender sender) {
        sender_ = sender ? std::make_shared<Sender>(std::move(sender)) : nullptr;
    }

    bool CodexBridge::receive(const nlohmann::json& bridgeMessage) {
        using Kind = protocol::JsonRpcKind;
        const auto kind = bridgeMessage.find("kind");
        const auto payload = bridgeMessage.find("payload");
        bool valid = kind != bridgeMessage.end() && kind->is_string();
        if (valid && *kind != "appserver") {
            if (*kind == "bridge.connection" && connectionId_) {
                transportDisconnected("connection changed");
            }
            updateBridgeState(bridgeMessage);
            observations_.authority();
            if (const auto handler = bridgeEventHandler_;
                handler &&
                (*kind != "bridge.provider" || bridgeMessage.value("providerGeneration", nlohmann::json{}) == providerGeneration_)) {
                try {
                    (*handler)(bridgeMessage);
                } catch (...) {
                    std::clog << "codex-frontend: bridge event callback failed\n";
                }
            }
        } else if (valid && bridgeMessage.contains("seq") && bridgeMessage.at("seq").is_number_integer() &&
                   bridgeMessage.at("seq") < providerFirstSequence_) {
            // The bridge assigned this envelope before the current provider existed.
        } else if (valid && payload != bridgeMessage.end() && payload->is_object()) {
            const auto type = protocol::classifyJsonRpc(*payload);
            const auto id = protocol::jsonRpcIdKey(*payload);
            valid = type != Kind::Invalid;
            if (type == Kind::Notification) {
                observations_.lifecycle(*payload);
            }
            auto request = type == Kind::Response && id ? pending_.extract(*id) : decltype(pending_)::node_type{};
            // A bridge-generated failure of a forwarded request has exactly the same
            // envelope as a rejection before forwarding. Neither proves non-delivery.
            const auto error = payload->find("error");
            const bool ambiguous = error != payload->end() && error->is_object() && error->value("code", nlohmann::json{}) == -32002;
            if (request) {
                const auto& pending = request.mapped();
                if (!pending.retired && !pending.interrupt.empty() && !payload->contains("error")) {
                    observations_.turns_[pending.conversation].live.insert(pending.interrupt);
                }
                if (!pending.conversation.empty()) {
                    observations_.submitted(pending.conversation,
                                            *payload,
                                            pending.terminals.get(),
                                            observationMessage(*payload),
                                            pending.retired,
                                            ambiguous || pending.binding != observations_.status_.generation);
                }
            }
            if (const auto raw = rawHandler_; raw && (type == Kind::Request || !observationMessage(*payload))) {
                try {
                    (*raw)(protocol::AppServerDirection::FromAppServer, *payload);
                } catch (...) {
                    std::clog << "codex-frontend: raw inbound callback failed\n";
                }
            }
            if (request) {
                request.mapped().complete(*payload,
                                          error == payload->end() ? Disposition::Confirmed
                                          : ambiguous             ? Disposition::Uncertain
                                                                  : Disposition::Refused);
            } else if (type == Kind::Notification || type == Kind::Request) {
                const auto& handlers = type == Kind::Request ? serverRequestHandlers_ : serverNotificationHandlers_;
                const auto handler = handlers.find(*protocol::jsonRpcMethod(*payload));
                if (type == Kind::Request && failedRefusals_) {
                    try {
                        if (!sendServerError(payload->at("id"), -32601, "Unattended server request refused", nullptr)) {
                            ++*failedRefusals_;
                        }
                    } catch (...) {
                        ++*failedRefusals_;
                    }
                } else if (handler != handlers.end()) {
                    try {
                        const auto dispatch = handler->second;
                        (*dispatch)(*payload);
                    } catch (...) {
                        std::clog << "codex-frontend: server event callback failed\n";
                        if (id) {
                            sendServerError(payload->at("id"), -32603, "frontend request handler failed", nullptr);
                        }
                    }
                } else if (id) {
                    sendServerError(payload->at("id"), -32601, "frontend has no handler for the server request", nullptr);
                }
            }
        } else {
            valid = false;
        }
        return valid;
    }

    bool CodexBridge::sendRawJson(const nlohmann::json& appServerMessage) {
        const auto kind = protocol::classifyStrictJsonRpc(appServerMessage);
        const auto id = protocol::jsonRpcIdKey(appServerMessage);
        const bool admitted = kind == protocol::JsonRpcKind::Request
                                  ? id && !observationMessage(appServerMessage) && pending_.try_emplace(*id).second
                                  : kind != protocol::JsonRpcKind::Invalid;
        return admitted && sendAppServerMessage(appServerMessage);
    }

    void CodexBridge::onRawJson(RawHandler handler) {
        rawHandler_ = handler ? std::make_shared<RawHandler>(std::move(handler)) : nullptr;
    }

    void CodexBridge::onBridgeEvent(BridgeEventHandler handler) {
        bridgeEventHandler_ = handler ? std::make_shared<BridgeEventHandler>(std::move(handler)) : nullptr;
    }

    void CodexBridge::transportDisconnected(std::string_view reason) {
        connectionId_.reset();
        controllerConnectionId_.reset();
        role_.reset();
        providerGeneration_ = 0;
        providerFirstSequence_ = 0;
        providerReady_ = false;
        failPending(reason, -32020);
    }

    void CodexBridge::Pending::complete(const nlohmann::json& message, Disposition disposition, SendResult result) const noexcept {
        try {
            if (handler) {
                handler(message, disposition, result);
            }
        } catch (...) {
            std::clog << "codex-frontend: response callback failed\n";
        }
    }

    void CodexBridge::failPending(std::string_view reason, int code) noexcept {
        auto pending = std::exchange(pending_, {});
        observations_.disconnected();
        for (const auto& [key, request] : pending) {
            request.complete(protocol::jsonRpcError(nlohmann::json::parse(key), code, reason), Disposition::Uncertain);
        }
    }

    bool CodexBridge::claimController() {
        return sendBridgeCommand({{"kind", "bridge.controller"}, {"action", "claim"}}) == SendResult::Accepted;
    }

    bool CodexBridge::releaseController() {
        return sendBridgeCommand({{"kind", "bridge.controller"}, {"action", "release"}}) == SendResult::Accepted;
    }

    bool CodexBridge::transferController(std::string targetConnectionId) {
        return sendBridgeCommand(
                   {{"kind", "bridge.controller"}, {"action", "transfer"}, {"targetConnectionId", std::move(targetConnectionId)}}) ==
               SendResult::Accepted;
    }

    const std::optional<std::string>& CodexBridge::connectionId() const noexcept {
        return connectionId_;
    }

    const std::optional<std::string>& CodexBridge::controllerConnectionId() const noexcept {
        return controllerConnectionId_;
    }

    std::optional<protocol::Role> CodexBridge::role() const noexcept {
        return role_;
    }

    bool CodexBridge::isController() const noexcept {
        return role_ == protocol::Role::Controller;
    }

    std::uint64_t CodexBridge::providerGeneration() const noexcept {
        return providerGeneration_;
    }

    bool CodexBridge::providerReady() const noexcept {
        return providerReady_;
    }

    std::string
    CodexBridge::requestTyped(std::string_view method, std::optional<nlohmann::json> params, PendingHandler handler, bool observation) {
        const auto prefix = (observation ? "observation:" : "") + connectionId_.value_or("unconnected-frontend") + "-request-";
        std::string id, key;
        do {
            id = prefix + std::to_string(nextRequestNumber_++);
            key = nlohmann::json(id).dump();
        } while (pending_.contains(key));
        Pending request{std::move(handler), {}, {}, {}};
        if (!connectionId_ || !providerReady_) {
            request.complete(protocol::jsonRpcError(id,
                                                    connectionId_ ? -32002 : -32021,
                                                    connectionId_ ? "app-server provider is not ready"
                                                                  : "frontend bridge connection is not established"),
                             Disposition::NotSubmitted,
                             SendResult::Unavailable);
        } else {
            nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
            if (params) {
                message["params"] = std::move(*params);
            }
            pending_.emplace(key, std::move(request));
            sendAppServerMessage(message);
        }
        return id;
    }

    bool CodexBridge::sendNotification(std::string_view method, std::optional<nlohmann::json> params) {
        nlohmann::json notification{{"jsonrpc", "2.0"}, {"method", method}};
        if (params) {
            notification["params"] = std::move(*params);
        }
        return connectionId_ && sendAppServerMessage(notification);
    }

    bool CodexBridge::sendServerResponse(const nlohmann::json& id, const nlohmann::json& result) {
        return id.is_null() ? false : sendAppServerMessage({{"jsonrpc", "2.0"}, {"id", id}, {"result", result}});
    }

    bool CodexBridge::sendServerError(const nlohmann::json& id, int code, std::string_view message, nlohmann::json data) {
        return id.is_null() ? false : sendAppServerMessage(protocol::jsonRpcError(id, code, message, std::move(data)));
    }

    bool CodexBridge::sendAppServerMessage(const nlohmann::json& message) {
        const bool request = protocol::classifyJsonRpc(message) == protocol::JsonRpcKind::Request;
        const bool observation = request && observationMessage(message);
        bool closing = false;
        if (request) {
            const auto& params = message.find("params");
            const auto& method = message.at("method");
            const auto thread = params != message.end() && params->is_object() ? params->value("threadId", nlohmann::json()) : nullptr;
            closing = observations_.authorized() && thread == observations_.status().binding.conversation &&
                      (method == "thread/archive" || method == "thread/unsubscribe");
            if (thread.is_string() && (method == "turn/start" || method == "turn/interrupt")) {
                auto& pending = pending_.at(*protocol::jsonRpcIdKey(message));
                pending.conversation = thread;
                pending.binding = observations_.status_.generation;
                if (method == "turn/start") {
                    // Allow one prior turn plus the peak number of overlapping starts on this thread.
                    std::size_t capacity = 2;
                    for (const auto& [key, peer] : pending_) {
                        if (!peer.retired && peer.terminals && peer.conversation == pending.conversation) {
                            pending.terminals = peer.terminals;
                            ++capacity;
                        }
                    }
                    if (!pending.terminals) {
                        pending.terminals = std::make_shared<Observations::Terminals>();
                    }
                    pending.terminals->capacity = std::max(pending.terminals->capacity, capacity);
                } else if (const auto id = params->find("turnId"); id != params->end() && id->is_string()) {
                    const auto it = observations_.turns_.find(pending.conversation);
                    const auto& target = id->get_ref<const std::string&>();
                    if (it == observations_.turns_.end() || it->second.lastTerminal != target || it->second.live.contains(target)) {
                        pending.interrupt = target;
                    }
                }
            }
        }
        const auto grant = observations_.status_.generation;
        const auto result = sendBridgeCommand({{"kind", "appserver"}, {"payload", message}});
        const bool sent = result == SendResult::Accepted;
        if (!sent && request) {
            if (auto failed = pending_.extract(*protocol::jsonRpcIdKey(message))) {
                if (!observation && !failed.mapped().retired &&
                    failed.mapped().conversation == observations_.status().binding.conversation) {
                    observations_.changed();
                }
                failed.mapped().complete(
                    protocol::jsonRpcError(message.at("id"), observation ? -32021 : -32020, "frontend bridge transport rejected request"),
                    Disposition::NotSubmitted,
                    result);
            }
        } else if (sent && !observation) {
            if (closing && grant == observations_.status_.generation) {
                observations_.invalidate("conversation closing");
            } else if (request && message.at("method") == "turn/interrupt") {
                if (auto pending = pending_.find(*protocol::jsonRpcIdKey(message)); pending != pending_.end()) {
                    pending->second.handedOff = true;
                }
            }
            if (const auto raw = rawHandler_) {
                try {
                    (*raw)(protocol::AppServerDirection::ToAppServer, message);
                } catch (...) {
                    std::clog << "codex-frontend: raw outbound callback failed\n";
                }
            }
        }
        return sent;
    }

    SendResult CodexBridge::sendBridgeCommand(nlohmann::json command) {
        const auto sender = sender_;
        auto result = SendResult::Unavailable;
        try {
            if (connectionId_ && sender) {
                result = (*sender)(command);
            }
        } catch (...) {
            transportDisconnected("frontend sender failed, delivery unknown");
            throw;
        }

        return result;
    }

    void CodexBridge::updateBridgeState(const nlohmann::json& message) {
        const auto& kind = message.at("kind");
        const auto stringMember = [&message](std::string_view name) {
            const auto member = message.find(name);
            return member != message.end() && member->is_string() ? member->get<std::string>() : std::string{};
        };
        if (kind == "bridge.connection" && stringMember("event") == "opened") {
            const auto id = message.find("connectionId");
            if (id != message.end() && id->is_string()) {
                connectionId_ = id->get<std::string>();
            }
            const std::string role = stringMember("role");
            role_ = role == "controller" ? std::optional<protocol::Role>(protocol::Role::Controller)
                    : role == "observer" ? std::optional<protocol::Role>(protocol::Role::Observer)
                                         : std::nullopt;
        } else if (kind == "bridge.controller") {
            const auto controller = message.find("controllerConnectionId");
            controllerConnectionId_ =
                controller != message.end() && controller->is_string() ? std::optional(controller->get<std::string>()) : std::nullopt;
            if (connectionId_) {
                role_ = controllerConnectionId_ && *controllerConnectionId_ == *connectionId_ ? protocol::Role::Controller
                                                                                              : protocol::Role::Observer;
            }
        } else if (kind == "bridge.provider") {
            const auto generation = message.find("providerGeneration");
            if (generation != message.end() && generation->is_number_integer() &&
                (generation->is_number_unsigned() || generation->get<std::int64_t>() >= 0) &&
                generation->get<std::uint64_t>() >= providerGeneration_) {
                const auto next = generation->get<std::uint64_t>();
                const bool replaced = providerGeneration_ != 0 && next > providerGeneration_;
                if (next > providerGeneration_) {
                    const auto sequence = message.find("seq");
                    providerFirstSequence_ =
                        sequence != message.end() && sequence->is_number_integer() ? sequence->get<std::uint64_t>() : 0;
                }
                providerGeneration_ = next;
                const auto state = stringMember("state");
                providerReady_ = state == "ready";
                if (replaced || state == "disconnected") {
                    const auto reason = stringMember("reason");
                    failPending(replaced         ? "app-server provider generation changed"
                                : reason.empty() ? "app-server disconnected"
                                                 : reason,
                                -32002);
                }
            }
        }
    }

} // namespace ai::openai::codex::frontend
