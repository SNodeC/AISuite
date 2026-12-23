/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef AI_OPENAI_CODEX_FRONTEND_CODEXBRIDGE_H
#define AI_OPENAI_CODEX_FRONTEND_CODEXBRIDGE_H

#include "ai/openai/codex/frontend/Observations.h"
#include "ai/openai/codex/frontend/SendResult.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace ai::openai::codex::frontend {

    class CodexBridge {
    public:
        using Sender = std::function<SendResult(const nlohmann::json&)>;
        using RawHandler = std::function<void(protocol::AppServerDirection, const nlohmann::json&)>;
        using BridgeEventHandler = std::function<void(const nlohmann::json&)>;

        template <typename Operation>
        using ResponseHandler = std::function<void(typename Operation::Response&)>;

        template <typename Operation>
        using EventHandler = std::function<void(typename Operation::Params&)>;

        explicit CodexBridge(Sender sender, agent::ObservationClock::time_point (*now)() = agent::ObservationClock::now);

        Observations& observations();
        void setSender(Sender sender);

        bool receive(const nlohmann::json& bridgeMessage);
        bool sendRawJson(const nlohmann::json& appServerMessage);
        void onRawJson(RawHandler handler);
        void onBridgeEvent(BridgeEventHandler handler);
        void transportDisconnected(std::string_view reason);

        template <typename Operation>
        std::string request(const typename Operation::Params& params, ResponseHandler<Operation> handler) {
            return requestTyped<Operation>(std::make_optional(params.getPayload()), std::move(handler), false);
        }

        template <typename Operation>
            requires(!Operation::paramsRequired)
        std::string request(ResponseHandler<Operation> handler) {
            return requestTyped<Operation>(std::nullopt, std::move(handler), false);
        }

        template <typename Operation>
        bool notify(const typename Operation::Params& params) {
            return sendNotification(Operation::method, std::make_optional(nlohmann::json(params.getPayload())));
        }

        template <typename Operation>
            requires(!Operation::paramsRequired)
        bool notify() {
            return sendNotification(Operation::method, std::nullopt);
        }

        template <typename Operation>
        void onServerRequest(EventHandler<Operation> handler) {
            registerHandler<Operation>(serverRequestHandlers_, std::move(handler));
        }

        template <typename Operation>
        void onServerNotification(EventHandler<Operation> handler) {
            registerHandler<Operation>(serverNotificationHandlers_, std::move(handler));
        }

        template <typename Operation>
        bool respond(const typename Operation::Params& request, const typename Operation::Response& response) {
            return sendServerResponse(request.jsonRpcId(), response.getPayload());
        }

        template <typename Operation>
        bool respondError(const typename Operation::Params& request, int code, std::string_view message, nlohmann::json data = nullptr) {
            return sendServerError(request.jsonRpcId(), code, message, std::move(data));
        }

#define AI_OPENAI_CODEX_DECLARE_CLIENT_REQUEST(OperationName, methodName)                                                                  \
    std::string methodName(const generated::client_requests::OperationName::Params& params,                                                \
                           ResponseHandler<generated::client_requests::OperationName> handler) {                                           \
        return request<generated::client_requests::OperationName>(params, std::move(handler));                                             \
    }
        AI_OPENAI_CODEX_CLIENT_REQUESTS(AI_OPENAI_CODEX_DECLARE_CLIENT_REQUEST)
#undef AI_OPENAI_CODEX_DECLARE_CLIENT_REQUEST

#define AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_REQUEST(OperationName, methodName)                                                    \
    std::string methodName(ResponseHandler<generated::client_requests::OperationName> handler) {                                           \
        return request<generated::client_requests::OperationName>(std::move(handler));                                                     \
    }
        AI_OPENAI_CODEX_PARAMETERLESS_CLIENT_REQUESTS(AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_REQUEST)
#undef AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_REQUEST

#define AI_OPENAI_CODEX_DECLARE_CLIENT_NOTIFICATION(OperationName, methodName)                                                             \
    bool methodName(const generated::client_notifications::OperationName::Params& params) {                                                \
        return notify<generated::client_notifications::OperationName>(params);                                                             \
    }
        AI_OPENAI_CODEX_CLIENT_NOTIFICATIONS(AI_OPENAI_CODEX_DECLARE_CLIENT_NOTIFICATION)
#undef AI_OPENAI_CODEX_DECLARE_CLIENT_NOTIFICATION

#define AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_NOTIFICATION(OperationName, methodName)                                               \
    bool methodName() {                                                                                                                    \
        return notify<generated::client_notifications::OperationName>();                                                                   \
    }
        AI_OPENAI_CODEX_PARAMETERLESS_CLIENT_NOTIFICATIONS(AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_NOTIFICATION)
#undef AI_OPENAI_CODEX_DECLARE_PARAMETERLESS_CLIENT_NOTIFICATION

#define AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_HANDLER(OperationName, methodName)                                                          \
    void on##OperationName(EventHandler<generated::server_requests::OperationName> handler) {                                              \
        onServerRequest<generated::server_requests::OperationName>(std::move(handler));                                                    \
    }
        AI_OPENAI_CODEX_SERVER_REQUESTS(AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_HANDLER)
#undef AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_HANDLER

#define AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_RESPONSE(OperationName, methodName)                                                         \
    bool respondTo##OperationName(const generated::server_requests::OperationName::Params& request,                                        \
                                  const generated::server_requests::OperationName::Response& response) {                                   \
        return respond<generated::server_requests::OperationName>(request, response);                                                      \
    }
        AI_OPENAI_CODEX_SERVER_REQUESTS(AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_RESPONSE)
#undef AI_OPENAI_CODEX_DECLARE_SERVER_REQUEST_RESPONSE

#define AI_OPENAI_CODEX_DECLARE_SERVER_NOTIFICATION_HANDLER(OperationName, methodName)                                                     \
    void on##OperationName(EventHandler<generated::server_notifications::OperationName> handler) {                                         \
        onServerNotification<generated::server_notifications::OperationName>(std::move(handler));                                          \
    }
        AI_OPENAI_CODEX_SERVER_NOTIFICATIONS(AI_OPENAI_CODEX_DECLARE_SERVER_NOTIFICATION_HANDLER)
#undef AI_OPENAI_CODEX_DECLARE_SERVER_NOTIFICATION_HANDLER

        bool claimController();
        bool releaseController();
        bool transferController(std::string targetConnectionId);

        const std::optional<std::string>& connectionId() const noexcept;
        const std::optional<std::string>& controllerConnectionId() const noexcept;
        std::optional<protocol::Role> role() const noexcept;
        bool isController() const noexcept;
        std::uint64_t providerGeneration() const noexcept;
        bool providerReady() const noexcept;

    private:
        enum class Disposition { NotSubmitted, Confirmed, Refused, Uncertain };
        using PendingHandler = std::function<void(nlohmann::json, Disposition, SendResult)>;
        using EventDispatcher = std::function<void(nlohmann::json)>;

        using Handlers = std::unordered_map<std::string, std::shared_ptr<EventDispatcher>>;

        template <typename Operation>
        static void registerHandler(Handlers& handlers, EventHandler<Operation> handler) {
            const std::string method(Operation::method);
            if (handler) {
                handlers[method] = std::make_shared<EventDispatcher>([handler = std::move(handler)](nlohmann::json message) {
                    typename Operation::Params params(std::move(message));
                    handler(params);
                });
            } else {
                handlers.erase(method);
            }
        }

        friend class Observations;
        friend class AutonomousController;
        std::optional<std::uint64_t> failedRefusals_;
        struct Pending {
            PendingHandler handler;
            std::string conversation;
            std::string interrupt; // Target until acknowledgement or matching terminal notification
            std::shared_ptr<Observations::Terminals> terminals;
            std::uint64_t binding = 0;
            bool handedOff = false;
            bool retired = false; // Thread closed or archived while the caller still awaits a response
            void complete(const nlohmann::json& message, Disposition disposition, SendResult result = SendResult::Accepted) const noexcept;
        };

        template <typename Operation>
        std::string requestTyped(std::optional<nlohmann::json> params, ResponseHandler<Operation> handler, bool observation) {
            return requestTyped(
                Operation::method,
                std::move(params),
                [handler = std::move(handler)](nlohmann::json message, Disposition, SendResult) {
                    if (handler) {
                        typename Operation::Response response(std::move(message));
                        handler(response);
                    }
                },
                observation);
        }

        std::string requestTyped(std::string_view method, std::optional<nlohmann::json> params, PendingHandler handler, bool observation);
        bool sendNotification(std::string_view method, std::optional<nlohmann::json> params);
        bool sendServerResponse(const nlohmann::json& id, const nlohmann::json& result);
        bool sendServerError(const nlohmann::json& id, int code, std::string_view message, nlohmann::json data);
        bool sendAppServerMessage(const nlohmann::json& message);
        SendResult sendBridgeCommand(nlohmann::json command);
        void updateBridgeState(const nlohmann::json& message);
        void failPending(std::string_view reason, int code) noexcept;

        Observations observations_;
        std::shared_ptr<Sender> sender_;
        std::shared_ptr<RawHandler> rawHandler_;
        std::shared_ptr<BridgeEventHandler> bridgeEventHandler_;
        std::unordered_map<std::string, Pending> pending_;
        Handlers serverRequestHandlers_;
        Handlers serverNotificationHandlers_;
        std::optional<std::string> connectionId_;
        std::optional<std::string> controllerConnectionId_;
        std::optional<protocol::Role> role_;
        std::uint64_t providerGeneration_ = 0;
        std::uint64_t providerFirstSequence_ = 0;
        bool providerReady_ = false;
        std::uint64_t nextRequestNumber_ = 1;
    };

} // namespace ai::openai::codex::frontend

#endif
