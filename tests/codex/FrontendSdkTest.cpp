/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "CommunicationTrace.h"
#include "TestHarness.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/client/ClientConnection.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <core/SNodeC.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
    namespace codex = ai::openai::codex;
    using codex::frontend::SendResult;

    class Endpoint final : public codex::frontend::client::TransportEndpoint {
    public:
        SendResult send(const nlohmann::json& message) override {
            tests::codex::traceCommunication("FrontendSdk", "transport-endpoint", "client-to-bridge", "send", message);
            sent.push_back(message);
            if (throwAfterWrite) {
                throw std::runtime_error("lost after handoff");
            }

            return SendResult::Accepted;
        }

        void close(std::string_view reason) noexcept override {
            tests::codex::traceCommunication("FrontendSdk", "transport-endpoint", "local", "close", {{"reason", reason}});
            ++closeCount;
            closeReason = reason;
        }

        std::vector<nlohmann::json> sent;
        std::string closeReason;
        std::size_t closeCount = 0;
        bool throwAfterWrite = false;
    };

    struct Diagnostic {
        explicit Diagnostic(int& calls)
            : calls(calls) {
        }

        [[noreturn]] Diagnostic(const Diagnostic& other)
            : calls(other.calls) {
            throw std::runtime_error("registered diagnostic must not be copied");
        }
        Diagnostic(Diagnostic&&) = default;

        [[noreturn]] void operator()(ai::openai::codex::protocol::AppServerDirection, const nlohmann::json&) {
            ++calls;
            throw std::runtime_error("diagnostic failed");
        }

        int& calls;
    };
} // namespace

int main(int argc, char** argv) {
    namespace clientRequests = ai::openai::codex::generated::client_requests;
    namespace v2 = ai::openai::codex::generated::v2;
    namespace frontend = ai::openai::codex::frontend;
    namespace client = frontend::client;

    core::SNodeC::init(argc, argv);
    tests::codex::TestHarness test;
    std::size_t connected = 0;
    std::size_t disconnected = 0;
    std::size_t failures = 0;
    std::size_t rawOutbound = 0;
    std::size_t rawInbound = 0;
    std::size_t bridgeEvents = 0;
    std::optional<v2::ThreadListResponse> typedResponse;

    frontend::CodexBridge sdk({});
    sdk.onRawJson([&](auto direction, const nlohmann::json& message) {
        tests::codex::traceCommunication("FrontendSdk",
                                         "frontend-sdk",
                                         direction == ai::openai::codex::protocol::AppServerDirection::ToAppServer ? "to-app-server"
                                                                                                                   : "from-app-server",
                                         "raw-json",
                                         message);
        if (direction == ai::openai::codex::protocol::AppServerDirection::ToAppServer) {
            ++rawOutbound;
        } else {
            ++rawInbound;
        }
    });
    sdk.onBridgeEvent([&](const nlohmann::json& event) {
        tests::codex::traceCommunication("FrontendSdk", "frontend-sdk", "from-bridge", "telemetry", event);
        ++bridgeEvents;
    });
    client::ClientConnection connection(
        sdk,
        {.onConnected =
             [&] {
                 tests::codex::traceCommunication("FrontendSdk", "client-connection", "lifecycle", "connected");
                 ++connected;
             },
         .onDisconnected =
             [&] {
                 tests::codex::traceCommunication("FrontendSdk", "client-connection", "lifecycle", "disconnected");
                 ++disconnected;
             },
         .onFailure =
             [&](std::string reason) {
                 tests::codex::traceCommunication("FrontendSdk", "client-connection", "lifecycle", "failure", {{"reason", reason}});
                 ++failures;
             }});
    Endpoint endpoint;

    test.expect(connection.attach(endpoint), "the production ClientConnection accepts its first transport endpoint");
    connection.connected(endpoint);
    test.expect(connection.online() && connected == 1, "transport connection enters the online callback once");

    connection.receive(
        endpoint, {{"kind", "bridge.connection"}, {"event", "opened"}, {"connectionId", "frontend-7"}, {"role", "observer"}, {"seq", 1}});
    connection.receive(endpoint, {{"kind", "bridge.controller"}, {"controllerConnectionId", "frontend-7"}, {"seq", 2}});
    connection.receive(endpoint, {{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 1}, {"seq", 3}});
    test.expect(sdk.connectionId() == std::optional<std::string>{"frontend-7"} && sdk.isController(),
                "bridge telemetry establishes identity and controller role");

    const v2::ThreadListParams params({{"limit", 3}, {"archived", false}});
    const std::string requestId = sdk.threadList(params, [&](v2::ThreadListResponse& response) {
        tests::codex::traceCommunication("FrontendSdk", "typed-callback", "from-app-server", "thread/list", response.getRaw());
        typedResponse = response;
    });
    test.expect(endpoint.sent.size() == 1 && endpoint.sent.front().at("kind") == "appserver",
                "typed SDK command uses the production bridge envelope sender");
    test.expect(endpoint.sent.front().at("payload").at("method") == clientRequests::ThreadList::method &&
                    endpoint.sent.front().at("payload").at("params") == params.getRaw(),
                "typed parameters are represented by the unchanged app-server JSON payload");
    test.expectEqual(endpoint.sent.front().at("payload").at("id").get<std::string>(),
                     requestId,
                     "the typed callback is correlated by the emitted JSON-RPC id");

    const nlohmann::json responsePayload{
        {"jsonrpc", "2.0"}, {"id", requestId}, {"result", {{"data", nlohmann::json::array()}, {"nextCursor", nullptr}}}};
    connection.receive(
        endpoint,
        {{"kind", "appserver"}, {"connectionId", "frontend-7"}, {"role", "controller"}, {"seq", 3}, {"payload", responsePayload}});
    test.expect(typedResponse && typedResponse->getRaw() == responsePayload && typedResponse->data().items().empty(),
                "typed callback and getRaw expose the same complete app-server response");
    test.expect(rawOutbound == 1 && rawInbound == 1, "raw observation reports both SDK directions exactly once");
    test.expect(bridgeEvents == 3, "non-app-server telemetry remains separately observable");

    std::optional<v2::ThreadStartResponse> threadStartResponse;
    const v2::ThreadStartParams startParams(nlohmann::json{{"cwd", "/tmp"}});
    const std::string startRequestId = sdk.threadStart(startParams, [&](v2::ThreadStartResponse& response) {
        threadStartResponse = response;
    });
    test.expect(endpoint.sent.back().at("payload").at("params") == nlohmann::json{{"cwd", "/tmp"}},
                "thread/start sends cwd as a JSON object through the production SDK");
    const nlohmann::json appServerResponseWithoutVersion{{"id", startRequestId},
                                                         {"result", {{"thread", {{"id", "thread-from-real-envelope"}}}}}};
    connection.receive(endpoint,
                       {{"kind", "appserver"},
                        {"connectionId", "frontend-7"},
                        {"role", "controller"},
                        {"seq", 4},
                        {"payload", appServerResponseWithoutVersion}});
    test.expect(threadStartResponse && threadStartResponse->isJsonRpcResponse() &&
                    threadStartResponse->thread().id() == std::optional<std::string>{"thread-from-real-envelope"} &&
                    threadStartResponse->getRaw() == appServerResponseWithoutVersion,
                "typed responses unwrap the real app-server id/result envelope without requiring jsonrpc");

    const nlohmann::json appServerNotificationWithoutVersion{{"method", "thread/started"},
                                                             {"params", {{"thread", {{"id", "thread-from-real-notification"}}}}}};
    const v2::ThreadStartedNotification notification(appServerNotificationWithoutVersion);
    test.expect(notification.thread().id() == std::optional<std::string>{"thread-from-real-notification"} &&
                    notification.getRaw() == appServerNotificationWithoutVersion,
                "typed notifications unwrap the real app-server method/params envelope without requiring jsonrpc");

    std::optional<v2::ThreadListResponse> providerRestartResponse;
    sdk.threadList(params, [&](v2::ThreadListResponse& response) {
        providerRestartResponse = response;
    });
    connection.receive(endpoint,
                       {{"kind", "bridge.provider"},
                        {"state", "disconnected"},
                        {"providerGeneration", 1},
                        {"reason", "test provider restart"},
                        {"seq", 5}});
    test.expect(providerRestartResponse && providerRestartResponse->jsonRpcErrorCode() == std::optional<std::int64_t>{-32002},
                "provider loss retires pending callbacks exactly once");
    connection.receive(endpoint, {{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 2}, {"seq", 6}});
    test.expect(sdk.providerReady() && sdk.providerGeneration() == 2, "a new provider generation becomes independently ready");

    std::optional<v2::ThreadListResponse> disconnectedResponse;
    std::size_t throwingDisconnectCallbacks = 0;
    sdk.threadList(params, [&](v2::ThreadListResponse& response) {
        tests::codex::traceCommunication("FrontendSdk", "typed-callback", "local", "transport-error", response.getRaw());
        disconnectedResponse = response;
    });
    sdk.threadList(params, [&](v2::ThreadListResponse&) {
        ++throwingDisconnectCallbacks;
        throw nlohmann::json::type_error::create(302, "disconnect callback failure", nullptr);
    });
    connection.detach(endpoint, "test transport loss");
    test.expect(disconnected == 1 && !connection.online() && !connection.attached(),
                "transport detach publishes one disconnected transition");
    test.expect(disconnectedResponse && disconnectedResponse->jsonRpcErrorCode() == std::optional<std::int64_t>{-32020},
                "transport loss deterministically retires a pending typed callback");
    test.expect(throwingDisconnectCallbacks == 1, "a throwing disconnect callback is contained and invoked exactly once");
    connection.detach(endpoint, "duplicate detach");
    test.expect(disconnected == 1, "duplicate detach does not repeat the disconnect callback");
    test.expect(failures == 0 && endpoint.closeCount == 0, "normal detach is not misclassified as failure or local close");

    endpoint.throwAfterWrite = true;
    test.expect(connection.attach(endpoint), "reattach before ambiguous creation");
    connection.connected(endpoint);
    connection.receive(endpoint, {{"kind", "bridge.connection"}, {"event", "opened"}, {"connectionId", "next"}, {"role", "controller"}});
    connection.receive(endpoint, {{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 1}});
    sdk.observations().enable({.conversation = "new", .workspace = "/workspace"}, {});
    connection.detach(endpoint, "lost after handoff");
    core::SNodeC::tick();
    test.expect(sdk.observations().status().creationUnresolved && !sdk.observations().status().recoverable(),
                "a throwing endpoint cannot establish that creation was never submitted");

    using Json = nlohmann::json;
    frontend::CodexBridge callbacks([](const Json&) {
        return SendResult::Accepted;
    });
    std::vector<int> calls;
    callbacks.onBridgeEvent([&, n = 0](const Json&) mutable {
        calls.push_back(++n);
        if (n == 2) {
            callbacks.onBridgeEvent({});
        }
    });
    callbacks.receive({{"kind", "bridge.connection"}, {"event", "opened"}, {"connectionId", "frontend"}, {"role", "controller"}});
    callbacks.receive({{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 1}});
    callbacks.receive({{"kind", "bridge.diagnostic"}});
    test.expect(calls == std::vector<int>{1, 2}, "bridge event handler preserves mutable state and can unregister itself");

    calls.clear();
    callbacks.onRawJson([&, n = 0](auto, const Json&) mutable {
        calls.push_back(++n);
        if (n == 2) {
            callbacks.onRawJson([&](auto, const Json&) {
                calls.push_back(3);
                callbacks.onRawJson({});
            });
        }
    });
    const auto command = callbacks.threadList(params, {});
    callbacks.receive({{"kind", "appserver"}, {"payload", {{"id", command}, {"result", Json::object()}}}});
    const Json started{{"kind", "appserver"}, {"payload", {{"method", "turn/started"}, {"params", Json::object()}}}};
    callbacks.receive(started);
    callbacks.receive(started);
    test.expect(calls == std::vector<int>{1, 2, 3}, "the same raw registration receives both directions until replaced");
    callbacks.onRawJson({});

    calls.clear();
    callbacks.onTurnStarted([&, n = 0](auto&) mutable {
        calls.push_back(++n);
        if (n == 2) {
            callbacks.onTurnStarted({});
        }
    });
    callbacks.receive(started);
    callbacks.receive(started);
    callbacks.receive(started);
    test.expect(calls == std::vector<int>{1, 2}, "typed notification registration is stable until unregistration");
    calls.clear();
    std::vector<Json> replies;
    callbacks.setSender([&](const Json& envelope) {
        replies.push_back(envelope.at("payload"));
        return SendResult::Accepted;
    });
    callbacks.onCommandExecutionRequestApproval([&, n = 0](auto&) mutable {
        calls.push_back(++n);
        if (n == 2) {
            callbacks.onCommandExecutionRequestApproval({});
        }
        throw std::runtime_error("decline this request");
    });
    for (int id : {71, 72, 73}) {
        callbacks.receive({{"kind", "appserver"},
                           {"payload", {{"id", id}, {"method", "item/commandExecution/requestApproval"}, {"params", Json::object()}}}});
    }
    test.expect(calls == std::vector<int>{1, 2} && replies.size() == 3 && replies[0].at("error").at("code") == -32603 &&
                    replies[2].at("error").at("code") == -32601,
                "typed request callback keeps its state, throws safely and unregisters to the normal refusal path");

    int diagnostics = 0;
    int completions = 0;
    callbacks.onRawJson(Diagnostic(diagnostics));
    try {
        const auto id = callbacks.threadList(params, [&](const auto& response) {
            if (response) {
                ++completions;
            }
        });
        callbacks.receive({{"kind", "appserver"}, {"payload", {{"id", id}, {"result", {{"data", Json::array()}}}}}});
    } catch (...) {
        test.expect(false, "raw presentation cannot throw into transport or response processing");
    }
    test.expect(diagnostics == 2 && completions == 1, "throwing diagnostic cannot suppress either direction or typed completion");
    callbacks.onRawJson({});
    int sent = 0;
    callbacks.setSender([&, n = 0](const Json&) mutable {
        if (++n == 2) {
            callbacks.setSender({});
        }
        sent = n;
        return SendResult::Accepted;
    });
    test.expect(callbacks.claimController() && callbacks.releaseController() && !callbacks.claimController() && sent == 2,
                "a transport registration survives through its own removal");

    callbacks.transportDisconnected("test");
    test.expect(completions == 1, "successful response is no longer pending at teardown");

    frontend::CodexBridge collision([](const Json&) {
        return SendResult::Accepted;
    });
    collision.receive({{"kind", "bridge.connection"}, {"event", "opened"}, {"connectionId", "a"}, {"role", "controller"}});
    collision.receive({{"kind", "bridge.provider"}, {"state", "ready"}, {"providerGeneration", 1}});
    const auto raw = [&](Json id) {
        return collision.sendRawJson({{"jsonrpc", "2.0"}, {"id", id}, {"method", "thread/list"}});
    };
    test.expect(raw("a-request-1") && !raw("a-request-1") && raw(7) && raw("7"), "raw request reservations preserve ID type");
    int outcomes = 0;
    const auto call = collision.threadList(params, [&](const auto& response) {
        test.expect(response.getRaw().value("metadata", "") == "intact", "typed response preserves the complete envelope");
        ++outcomes;
    });
    test.expect(call != "a-request-1" && !raw(call), "raw and typed calls cannot steal each other's IDs");
    const Json answer{{"kind", "appserver"}, {"payload", {{"id", call}, {"result", {{"data", Json::array()}}}, {"metadata", "intact"}}}};
    collision.receive(answer);
    collision.receive(answer);
    test.expect(outcomes == 1, "typed call is completed only once");
    collision.setSender([](const Json&) -> SendResult {
        throw std::runtime_error("transport");
    });
    bool threw = false;
    try {
        collision.threadList(params, [&](const auto& response) {
            test.expect(!collision.providerReady() && response.jsonRpcErrorCode() == -32020, "failed sender retires authority first");
            ++outcomes;
        });
    } catch (const std::runtime_error&) {
        threw = true;
    }
    test.expect(threw && outcomes == 2, "sender exception propagates after exactly one terminal callback");

    connection.shutdown();
    core::SNodeC::free();

    return test.result();
}
