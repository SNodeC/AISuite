/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "TestHarness.h"
#include "ai/openai/codex/bridge/CodexBridge.h"
#include "ai/openai/codex/bridge/Endpoint.h"
#include "ai/openai/codex/frontend/AutonomousController.h"
#include "ai/openai/codex/frontend/StreamSocketContextFactory.h"
#include "ai/openai/codex/frontend/client/ClientConnection.h"
#include "ai/openai/codex/frontend/client/StreamSocketContextFactory.h"
#ifdef TEST_WEBSOCKET
#include "ai/openai/codex/frontend/client/WebSocketClient.h"
#include "apps/codex-bridge/WebSocketApplication.h"

#include <express/legacy/in/WebApp.h>
#endif

#include <chrono>
#include <core/SNodeC.h>
#include <net/in/stream/legacy/SocketClient.h>
#include <net/in/stream/legacy/SocketServer.h>
#include <utils/Config.h>

namespace {
    using namespace ai::openai::codex;
    namespace client = frontend::client;
    namespace tcp = net::in::stream::legacy;
    using Address = net::in::SocketAddress;
    constexpr std::size_t limit = 4096;

    struct Provider final : bridge::AppServerEndpoint {
        bridge::CodexBridge router;
        int reads = 0;

        bool isConnected() const noexcept override {
            return true;
        }

        bool send(const nlohmann::json& request) override {
            const bool read = request.at("method") == "thread/read" && request.at("params").at("threadId") == "alpha";
            if (read) {
                ++reads;
                core::EventReceiver::atNextTick([this, id = request.at("id")] {
                    router.receiveFromAppServer(
                        {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}}}});
                });
            }

            return read;
        }
    };

    void await(auto condition) {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + seconds(2);
        while (!condition() && steady_clock::now() < deadline) {
            core::SNodeC::tick(utils::Timeval({0, 10000}));
        }
    }

    void exercise(tests::codex::TestHarness& test,
                  Provider& provider,
                  frontend::AutonomousController& owner,
                  client::ClientConnection& connection,
                  auto& server,
                  auto& socket) {
        server.getConfig()->Instance::forceUnrequired();
        socket.getConfig()->Instance::forceUnrequired();
        socket.getConfig()->setReconnect(true)->setReconnectTime(0.05);
        server.listen(Address("127.0.0.1", 0), [&](const Address& address, core::socket::State state) {
            test.expect(state == core::socket::State::OK, "listen on loopback");
            socket.connect(address, [&](const Address&, core::socket::State result) {
                test.expect(result == core::socket::State::OK, "connect to bridge");
            });
        });
        test.expect(utils::Config::bootstrap(), "bootstrap");

        auto& sdk = owner.bridge();
        auto& events = sdk.observations();
        const auto& status = events.status();
        const auto ready = [&] {
            return owner.ready();
        };
        const auto detached = [&] {
            return !connection.attached();
        };
        await(ready);
        test.expect(ready() && provider.reads == 1, "initial conversation ready");

        connection.disconnect("disconnect first");
        await(detached);
        bool failed = false;
        sdk.threadList(generated::v2::ThreadListParams{}, [&](auto& response) {
            failed = !response;
        });
        events.enable({.conversation = "alpha"}, {});
        test.expect(detached() && failed && status.recoverable(), "offline send cannot poison the binding");
        await(ready);
        test.expect(ready() && provider.reads == 2, "fresh read after disconnected send");

        connection.disconnect("closing");
        events.enable({.conversation = "alpha"}, {});
        test.expect(connection.online() && status.recoverable(), "send during close is recoverable before detach");
        await(detached);
        test.expect(detached() && status.recoverable(), "loss preserves recoverability");
        await(ready);
        test.expect(ready() && provider.reads == 3, "fresh read after closing send");

        const int before = provider.reads;
        events.enable({.conversation = std::string(1, '\xff')}, {});
        test.expect(status.state == "suspended" && !status.failure.empty(), "unencodable read refused immediately");
        events.enable({.conversation = std::string(limit, 'x')}, {});
        test.expect(status.state == "suspended" && !status.failure.empty(), "oversized read refused immediately");
        const auto epoch = status.generation;
        connection.disconnect("after refusal");
        await(detached);
        await([&] {
            return sdk.providerReady() && sdk.isController();
        });
        test.expect(sdk.providerReady() && sdk.isController() && status.generation == epoch && !status.failure.empty() &&
                        status.state == "suspended" && provider.reads == before,
                    "oversized read stays suspended across reconnect");

        connection.shutdown();
        core::SNodeC::free();
    }
} // namespace

int main([[maybe_unused]] int argc, char** argv) {
    core::SNodeC::init(1, argv);
    tests::codex::TestHarness test;
    Provider provider;
    provider.router.setAppServer(&provider);
    provider.router.appServerConnected();
    provider.router.setAppServerReady();

    frontend::AutonomousController owner;
    owner.configure({.conversation = "alpha"}, "");
    client::ClientConnection connection(owner.bridge());
#ifdef TEST_WEBSOCKET
    if (argc > 1 && std::string_view(argv[1]) == "websocket") {
        express::legacy::in::WebApp server("observation-server");
        apps::codex_bridge::configureWebSocketApplication(server, provider.router, "/codex", limit);
        client::linkWebSocketClient();
        auto binding = std::make_shared<client::WebSocketBinding>(connection, limit);
        client::WebSocketHttpClient<tcp::SocketClient> socket(
            "observation-client",
            [binding](const auto& request) {
                binding->beginUpgrade(request, "/codex");
            },
            [binding](const auto& request) {
                binding->httpDisconnected(request);
            },
            binding);
        exercise(test, provider, owner, connection, server, socket);
    } else
#endif
    {
        tcp::SocketServer<frontend::StreamSocketContextFactory, bridge::CodexBridge&, std::size_t> server(
            "observation-server", provider.router, std::size_t{limit});
        tcp::SocketClient<client::StreamSocketContextFactory, client::ClientConnection&, std::size_t> socket(
            "observation-client", connection, std::size_t{limit});
        exercise(test, provider, owner, connection, server, socket);
    }

    return test.result();
}
