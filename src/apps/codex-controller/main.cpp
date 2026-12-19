/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/agent/Observation.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/Observations.h"
#include "ai/openai/codex/frontend/client/ClientConnection.h"
#include "ai/openai/codex/frontend/client/StreamSocketContextFactory.h"
#include "ai/openai/codex/protocol/RuntimePaths.h"
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
#include "ai/openai/codex/frontend/client/WebSocketClient.h"
#endif
#include "apps/codex-controller/ClientSession.h"
#include "apps/codex-controller/CommandParser.h"
#include "apps/codex-controller/Configuration.h"
#include "apps/codex-controller/Presenter.h"
#include "apps/codex-controller/StdinReader.h"
#include "core/SNodeC.h"

#include <cstdlib>
#include <net/in/stream/legacy/SocketClient.h>
#include <net/in6/stream/legacy/SocketClient.h>
#include <net/stdio/stream/Client.h>
#include <net/stdio/stream/config/ConfigClient.h>
#include <net/un/stream/legacy/SocketClient.h>
#if defined(AISUITE_CODEX_FRONTEND_TLS)
#include <net/in/stream/tls/SocketClient.h>
#include <net/in6/stream/tls/SocketClient.h>
#endif
#if defined(AISUITE_CODEX_FRONTEND_RFCOMM)
#include <net/rc/stream/legacy/SocketClient.h>
#include <net/rc/stream/tls/SocketClient.h>
#endif
#include "utils/Config.h"

#include <exception>
#include <iostream>
#include <utility>
#include <variant>

namespace web::http::client {
    class MasterRequest;
}

namespace {

    template <typename Client>
    void configureStreamClient(Client& client, bool disabled) {
        client.getConfig()->Instance::setDisabled(disabled);
        client.getConfig()->Connection::setReadTimeout(utils::Timeval({0, 0}));
        client.getConfig()->Connection::setWriteTimeout(utils::Timeval({0, 0}));
        client.getConfig()->Connection::setMaximumWriteQueueBytes(apps::codex_controller::DefaultMaximumWriteQueueBytes);
    }

} // namespace

int main(int argc, char* argv[]) {
    namespace app = apps::codex_controller;
    namespace frontend = ai::openai::codex::frontend;
    namespace client = ai::openai::codex::frontend::client;

    app::Configuration* const configuration = utils::Config::configRoot.newSubCommand<app::Configuration>();
    core::SNodeC::init(argc, argv);

    int result = 1;
    try {
        app::Presenter presenter(configuration->jsonOutput() ? app::OutputMode::Json : app::OutputMode::Human);
        app::CommandParser parser;
        frontend::CodexBridge sdk({});

        std::string activeTransport;
        std::function<void()> connectSelected;
        std::shared_ptr<core::socket::stream::ClientFlowController> selectedFlow;
        std::function<void()> requestReconnect;
        std::function<void()> requestQuit;
        std::function<void()> continueReconnect;
        app::StdinReader* input = nullptr;
        bool eventLoopRunning = false;
        bool reconnectPending = false;
        bool shutdownRequested = false;

        client::ClientConnection connection(
            sdk,
            client::ClientConnectionCallbacks{.onConnected =
                                                  [&] {
                                                      presenter.connected(activeTransport);
                                                      if (presenter.outputMode() == app::OutputMode::Human) {
                                                          presenter.localMessage("enter 'help' for commands");
                                                      }
                                                  },
                                              .onDisconnected =
                                                  [&] {
                                                      presenter.disconnected();
                                                  },
                                              .onFailure =
                                                  [&](std::string reason) {
                                                      presenter.error(reason);
                                                  }});

        app::ClientSession session(
            sdk,
            presenter,
            *configuration,
            [&] {
                if (requestReconnect) {
                    requestReconnect();
                } else {
                    presenter.error("no frontend transport has been selected");
                }
            },
            [&] {
                if (requestQuit) {
                    requestQuit();
                }
            });

        const std::size_t maximumFrameBytes = configuration->maximumFrameBytes();
        using StreamFactory = client::StreamSocketContextFactory;

        net::un::stream::legacy::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> unixClient(
            "codex-controller-unix", connection, std::size_t(maximumFrameBytes));
        unixClient.getConfig()->Remote::setSunPath(ai::openai::codex::protocol::defaultFrontendSocketPath());
        configureStreamClient(unixClient, false);

        net::stdio::stream::Client<StreamFactory, client::ClientConnection&, std::size_t> stdioClient(
            "codex-controller-stdio", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(stdioClient, true);
        decltype(stdioClient)::FlowHandle stdioFlow;

        net::in::stream::legacy::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> ipv4Client(
            "codex-controller-ipv4", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(ipv4Client, true);
        ipv4Client.getConfig()->Remote::setHost("127.0.0.1");

        net::in6::stream::legacy::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> ipv6Client(
            "codex-controller-ipv6", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(ipv6Client, true);
        ipv6Client.getConfig()->Remote::setHost("::1");

#if defined(AISUITE_CODEX_FRONTEND_TLS)
        net::in::stream::tls::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> tlsIpv4Client(
            "codex-controller-tls-ipv4", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(tlsIpv4Client, true);
        tlsIpv4Client.getConfig()->Remote::setHost("127.0.0.1");

        net::in6::stream::tls::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> tlsIpv6Client(
            "codex-controller-tls-ipv6", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(tlsIpv6Client, true);
        tlsIpv6Client.getConfig()->Remote::setHost("::1");
#endif

#if defined(AISUITE_CODEX_FRONTEND_RFCOMM)
        net::rc::stream::legacy::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> rfcommClient(
            "codex-controller-rfcomm", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(rfcommClient, true);

        net::rc::stream::tls::SocketClient<StreamFactory, client::ClientConnection&, std::size_t> rfcommTlsClient(
            "codex-controller-rfcomm-tls", connection, std::size_t(maximumFrameBytes));
        configureStreamClient(rfcommTlsClient, true);
#endif

#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
        client::linkWebSocketClient();
        auto webSocketBinding = std::make_shared<client::WebSocketBinding>(connection, maximumFrameBytes);
        const auto beginWebSocket = [webSocketBinding, configuration](const std::shared_ptr<web::http::client::MasterRequest>& request) {
            webSocketBinding->beginUpgrade(request, configuration->webSocketEndpoint());
        };
        const auto endWebSocket = [webSocketBinding](const std::shared_ptr<web::http::client::MasterRequest>& request) {
            webSocketBinding->httpDisconnected(request);
        };

        client::WebSocketHttpClient<net::in::stream::legacy::SocketClient> webSocketIpv4Client(
            "codex-controller-websocket-ipv4", beginWebSocket, endWebSocket, webSocketBinding);
        configureStreamClient(webSocketIpv4Client, true);
        webSocketIpv4Client.getConfig()->Remote::setHost("127.0.0.1");

        client::WebSocketHttpClient<net::in6::stream::legacy::SocketClient> webSocketIpv6Client(
            "codex-controller-websocket-ipv6", beginWebSocket, endWebSocket, webSocketBinding);
        configureStreamClient(webSocketIpv6Client, true);
        webSocketIpv6Client.getConfig()->Remote::setHost("::1");

#if defined(AISUITE_CODEX_FRONTEND_TLS)
        client::WebSocketHttpClient<net::in::stream::tls::SocketClient> wssIpv4Client(
            "codex-controller-wss-ipv4", beginWebSocket, endWebSocket, webSocketBinding);
        configureStreamClient(wssIpv4Client, true);
        wssIpv4Client.getConfig()->Remote::setHost("127.0.0.1");

        client::WebSocketHttpClient<net::in6::stream::tls::SocketClient> wssIpv6Client(
            "codex-controller-wss-ipv6", beginWebSocket, endWebSocket, webSocketBinding);
        configureStreamClient(wssIpv6Client, true);
        wssIpv6Client.getConfig()->Remote::setHost("::1");
#endif
#endif

        std::size_t enabledCount = 0;
        const auto selectClient = [&](auto& configuredClient, std::string transport) {
            if (!configuredClient.getConfig()->Instance::getDisabled()) {
                ++enabledCount;
                activeTransport = std::move(transport);
                connectSelected = [&, clientHandle = &configuredClient] {
                    selectedFlow = clientHandle->connect([&](const auto&, core::socket::State state) {
                        if (state != core::socket::State::OK && state != core::socket::State::DISABLED) {
                            const std::string failure = "failed to connect using " + activeTransport + ": " + state.what();
                            core::EventReceiver::atNextTick([&, flow = selectedFlow, failure] {
                                if (eventLoopRunning && !shutdownRequested && flow && flow == selectedFlow && flow->isTerminated()) {
                                    presenter.error(failure);
                                }
                            });
                        }
                    });
                    selectedFlow->setOnFlowTerminated([&](const auto* flow) {
                        if (eventLoopRunning && !shutdownRequested && !reconnectPending && flow == selectedFlow.get() &&
                            session.starting()) {
                            session.fail("bridge transport terminated during startup");
                        }
                    });
                };
            }
        };

        const auto launchBridge = [&] {
            stdioFlow = stdioClient.launch([&](const auto&, core::socket::State state) {
                if (state != core::socket::State::OK && !shutdownRequested && !reconnectPending) {
                    presenter.error("failed to start private bridge: " + state.what());
                }
            });
            // The framework completes after both stream retirement and child reaping.
            stdioFlow->setOnCompleted([&](const core::socket::stream::stdio::Completion& result) {
                stdioFlow.reset();
                if (shutdownRequested) {
                    core::SNodeC::stop();
                } else if (reconnectPending) {
                    core::EventReceiver::atNextTick(continueReconnect);
                } else {
                    std::string message = "private bridge terminated unexpectedly";
                    if (const auto* exit = std::get_if<core::socket::stream::stdio::Exited>(&result.child)) {
                        if (WIFEXITED(exit->rawWaitStatus)) {
                            message += " with status " + std::to_string(WEXITSTATUS(exit->rawWaitStatus));
                        } else if (WIFSIGNALED(exit->rawWaitStatus)) {
                            message += " on signal " + std::to_string(WTERMSIG(exit->rawWaitStatus));
                        }
                    }
                    session.fail(std::move(message));
                }
            });
        };
        continueReconnect = [&] {
            if (eventLoopRunning && !shutdownRequested && reconnectPending && !stdioFlow) {
                if ((selectedFlow && !selectedFlow->isTerminated()) || connection.attached()) {
                    core::EventReceiver::atNextTick(continueReconnect);
                } else {
                    reconnectPending = false;
                    connectSelected();
                }
            }
        };
        requestReconnect = [&] {
            if (reconnectPending) {
                presenter.error("frontend reconnect is already in progress");
            } else if (!eventLoopRunning || shutdownRequested || (!selectedFlow && !stdioFlow)) {
                presenter.error("configured frontend transport is unavailable");
            } else {
                reconnectPending = true;
                connection.disconnect("explicit frontend reconnect");
                if (const auto flow = stdioFlow) {
                    flow->stop();
                } else if (selectedFlow) {
                    static_cast<void>(selectedFlow->terminateFlow());
                    core::EventReceiver::atNextTick(continueReconnect);
                }
            }
        };
        requestQuit = [&] {
            if (!shutdownRequested) {
                shutdownRequested = true;
                reconnectPending = false;
                if (sdk.observations().status().active()) {
                    sdk.observations().disable();
                }
                if (input != nullptr) {
                    input->stop();
                }
                connection.shutdown();
                if (selectedFlow) {
                    static_cast<void>(selectedFlow->terminateFlow());
                }
                if (const auto flow = stdioFlow) {
                    flow->stop();
                } else if (eventLoopRunning) {
                    core::SNodeC::stop();
                }
            }
        };

        app::StdinReader stdinReader(
            maximumFrameBytes,
            [&](std::string line) {
                session.execute(parser.parse(line));
            },
            [&] {
                if (!configuration->events()) {
                    requestQuit();
                }
            },
            [&](std::string reason) {
                presenter.error(reason);
                requestQuit();
            });
        input = &stdinReader;

        eventLoopRunning = true;
        core::EventReceiver::atNextTick([&] {
            if (!stdioClient.getConfig()->Instance::getDisabled()) {
                ++enabledCount;
                activeTransport = "Private bridge (stdio)";
                connectSelected = launchBridge;
            }
            selectClient(unixClient, "Unix JSONL");
            selectClient(ipv4Client, "IPv4 JSONL");
            selectClient(ipv6Client, "IPv6 JSONL");
#if defined(AISUITE_CODEX_FRONTEND_TLS)
            selectClient(tlsIpv4Client, "IPv4 TLS JSONL");
            selectClient(tlsIpv6Client, "IPv6 TLS JSONL");
#endif
#if defined(AISUITE_CODEX_FRONTEND_RFCOMM)
            selectClient(rfcommClient, "RFCOMM JSONL");
            selectClient(rfcommTlsClient, "RFCOMM TLS JSONL");
#endif
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
            selectClient(webSocketIpv4Client, "WebSocket IPv4");
            selectClient(webSocketIpv6Client, "WebSocket IPv6");
#if defined(AISUITE_CODEX_FRONTEND_TLS)
            selectClient(wssIpv4Client, "WSS IPv4");
            selectClient(wssIpv6Client, "WSS IPv6");
#endif
#endif
            if (enabledCount != 1) {
                session.fail("exactly one outgoing bridge transport must be enabled; found " + std::to_string(enabledCount));
            } else {
                connectSelected();
            }
        });

        result = core::SNodeC::start();
        if (session.failed()) {
            result = 1;
        }
        eventLoopRunning = false;
        stdinReader.stop();
        reconnectPending = false;
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
        webSocketBinding->shutdown();
#endif
        if (selectedFlow) {
            static_cast<void>(selectedFlow->terminateFlow());
        }
        connection.shutdown();
    } catch (const std::exception& exception) {
        std::cerr << "codex-controller: " << exception.what() << '\n';
    } catch (...) {
        std::cerr << "codex-controller: unexpected fatal error\n";
    }

    return result;
}
