/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/bridge/CodexBridge.h"
#include "ai/openai/codex/frontend/StreamSocketContextFactory.h"
#include "ai/openai/codex/protocol/RuntimePaths.h"
#include "apps/codex-bridge/Configuration.h"
#include "apps/codex-bridge/ProviderApplication.h"
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
#include "apps/codex-bridge/WebSocketApplication.h"
#endif
#include "core/SNodeC.h"
#include "core/file/File.h"
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
#include "express/legacy/in/WebApp.h"
#include "express/legacy/in6/WebApp.h"
#if defined(AISUITE_CODEX_FRONTEND_TLS)
#include "express/tls/in/WebApp.h"
#include "express/tls/in6/WebApp.h"
#endif
#include "web/http/ConfigHttpParser.h"
#include "web/http/ConfigWebSocket.h"
#include "web/http/server/ConfigHttpServer.h"
#endif
#include <core/socket/stream/stdio/DescriptorOwnership.h>
#include <net/in/stream/legacy/SocketServer.h>
#include <net/stdio/config/ConfigAddress.h>
#include <net/stdio/phy/stream/PhysicalSocket.h>
#include <net/stdio/stream/config/ConfigServer.h>
#if defined(AISUITE_CODEX_FRONTEND_TLS)
#include <net/in/stream/tls/SocketServer.h>
#endif
#include <net/in6/stream/legacy/SocketServer.h>
#if defined(AISUITE_CODEX_FRONTEND_TLS)
#include <net/in6/stream/tls/SocketServer.h>
#endif
#include "net/config/ConfigInstance.h"
#if defined(AISUITE_CODEX_FRONTEND_RFCOMM)
#include <net/rc/stream/legacy/SocketServer.h>
#include <net/rc/stream/tls/SocketServer.h>
#endif
#include "utils/Config.h"

#include <cerrno>
#include <cstddef>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <net/stdio/stream/Server.h>
#include <net/un/stream/legacy/SocketServer.h>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

    using Factory = ai::openai::codex::frontend::StreamSocketContextFactory;
    using StdioServer = net::stdio::stream::Server<Factory, ai::openai::codex::bridge::CodexBridge&, std::size_t>;

    void configureStdio(const StdioServer& server, core::Descriptor& output) {
        auto* config = server.getConfig();
        utils::Config::configRoot.finalCallback([config, &output] {
            const auto& root = utils::Config::configRoot;
            if (!config->Instance::getDisabled() && !root.isConfigOnly() && core::SNodeC::state() == core::State::INITIALIZED) {
                if (root.getOption("--daemonize")->as<bool>()) {
                    throw CLI::ValidationError("--daemonize", "stdio requires a foreground process");
                }
                const int inputFd = config->Local::getInputFd();
                const int outputFd = config->Local::getOutputFd();
                struct stat protocol{};
                struct stat diagnostics{};
                if (inputFd == STDOUT_FILENO || inputFd == STDERR_FILENO || ::fcntl(inputFd, F_GETFD) < 0 ||
                    ::fstat(outputFd, &protocol) != 0 || ::fstat(STDERR_FILENO, &diagnostics) != 0) {
                    throw CLI::ValidationError("stdio", "Invalid frontend descriptors");
                }
                if (outputFd == STDERR_FILENO ||
                    (protocol.st_dev == diagnostics.st_dev && protocol.st_ino == diagnostics.st_ino && !::isatty(outputFd))) {
                    throw CLI::ValidationError("stdio", "Separate protocol output from stderr");
                }
                for (const int fd : {inputFd, outputFd}) {
                    if (fd > STDERR_FILENO && ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
                        throw CLI::ValidationError("stdio", "Cannot isolate frontend descriptors");
                    }
                }
                // Reserve the protocol stream before SNode.C starts its console logger or the provider inherits descriptors.
                if (outputFd == STDOUT_FILENO) {
                    output = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
                    if (output.getFd() < 0) {
                        throw CLI::ValidationError("stdio", "Cannot preserve protocol stdout");
                    }
                }
                if (::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {
                    throw CLI::ValidationError("stdio", "Cannot redirect diagnostics");
                }
            }
        });
        server.setOnConnect([config, &output](auto*) {
            if (config->Local::getDescriptorOwnership() == net::stdio::config::DescriptorOwnership::TAKE) {
                output = -1;
            }
        });
    }

    template <typename Address>
    void reportListener(std::string_view name, const Address& address, const core::socket::State& state) {
        if (state == core::socket::State::OK) {
            std::clog << "codex-bridge: " << name << " listener bound at " << address.toString() << '\n';
        } else if (state == core::socket::State::DISABLED) {
            std::clog << "codex-bridge: " << name << " listener disabled\n";
        } else {
            std::cerr << "codex-bridge: " << name << " listener failed: " << state.what() << '\n';
        }
    }

#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
    void configureWebSocketPolicy(net::config::ConfigInstance* config, std::size_t maximumMessageBytes) {
        auto* http = config->getSubCommand<web::http::server::ConfigHttpServer>();
        http->setMaximumPendingRequests(1)->setAllowChunkedTransfer(false)->setAllowPipelining(false);
        http->getParserConfig()
            ->setMaximumStartLineBytes(8192)
            ->setMaximumHeaderLineBytes(8192)
            ->setMaximumHeaderBytes(65536)
            ->setMaximumHeaderFields(128)
            ->setMaximumBodyBytes(1);
        config->getSubCommand<web::http::ConfigWebSocket>()
            ->setMaximumFrameBytes(maximumMessageBytes)
            ->setMaximumMessageBytes(maximumMessageBytes)
            ->setMaximumFragments(4096);
    }
#endif

} // namespace

int main(int argc, char* argv[]) {
    apps::codex_bridge::Configuration* const configuration = utils::Config::configRoot.newSubCommand<apps::codex_bridge::Configuration>();
    core::SNodeC::init(argc, argv);

    int result = 1;
    try {
        std::string runtimeError;
        if (!ai::openai::codex::protocol::ensurePrivateRuntimeDirectory(&runtimeError)) {
            throw std::runtime_error(runtimeError);
        }
        ai::openai::codex::bridge::CodexBridge bridge(configuration->bridgeOptions());
        apps::codex_bridge::ProviderApplication provider(bridge, *configuration);
        const std::size_t maximumFrameBytes = configuration->maximumFrameBytes();

        const auto configure = [](auto* config, bool disabled) {
            config->Instance::setDisabled(disabled);
            config->Connection::setReadTimeout(0)->setWriteTimeout(0);
            config->Connection::setMaximumWriteQueueBytes(apps::codex_bridge::DefaultMaximumWriteQueueBytes);
        };
        const auto listen = [&configure](const auto& server, std::string_view name, bool disabled = true) {
            configure(server.getConfig(), disabled);
            server.listen([name](const auto& address, const core::socket::State& state) {
                reportListener(name, address, state);
            });
        };

        const auto unixServer = net::un::stream::legacy::Server<Factory>("codex-bridge", bridge, maximumFrameBytes);
        unixServer.getConfig()->Local::setSunPath(ai::openai::codex::protocol::defaultFrontendSocketPath());
        listen(unixServer, "unix", false);
        const auto ipv4Server = net::in::stream::legacy::Server<Factory>("codex-bridge-ipv4", bridge, maximumFrameBytes);
        ipv4Server.getConfig()->Local::setHost("127.0.0.1");
        listen(ipv4Server, "ipv4");
        const auto ipv6Server = net::in6::stream::legacy::Server<Factory>("codex-bridge-ipv6", bridge, maximumFrameBytes);
        ipv6Server.getConfig()->Local::setHost("::1");
        listen(ipv6Server, "ipv6");
#if defined(AISUITE_CODEX_FRONTEND_TLS)
        const auto tlsIpv4Server = net::in::stream::tls::Server<Factory>("codex-bridge-tls-ipv4", bridge, maximumFrameBytes);
        tlsIpv4Server.getConfig()->Local::setHost("127.0.0.1");
        listen(tlsIpv4Server, "tls-ipv4");
        const auto tlsIpv6Server = net::in6::stream::tls::Server<Factory>("codex-bridge-tls-ipv6", bridge, maximumFrameBytes);
        tlsIpv6Server.getConfig()->Local::setHost("::1");
        listen(tlsIpv6Server, "tls-ipv6");
#endif
#if defined(AISUITE_CODEX_FRONTEND_RFCOMM)
        const auto rfcommServer = net::rc::stream::legacy::Server<Factory>("codex-bridge-rfcomm", bridge, maximumFrameBytes);
        listen(rfcommServer, "rfcomm");
        const auto rfcommTlsServer = net::rc::stream::tls::Server<Factory>("codex-bridge-rfcomm-tls", bridge, maximumFrameBytes);
        listen(rfcommTlsServer, "rfcomm-tls");
#endif
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
        const auto listenWebSocket = [&](auto& app, std::string_view name, const char* host) {
            app.getConfig()->Local::setHost(host);
            configureWebSocketPolicy(app.getConfig(), maximumFrameBytes);
            apps::codex_bridge::configureWebSocketApplication(
                app, bridge, configuration->webSocketEndpoint(), maximumFrameBytes, configuration->webRoot());
            listen(app, name);
        };
        express::legacy::in::WebApp webSocketIpv4App("codex-bridge-websocket-ipv4");
        express::legacy::in6::WebApp webSocketIpv6App("codex-bridge-websocket-ipv6");
        listenWebSocket(webSocketIpv4App, "websocket-ipv4", "127.0.0.1");
        listenWebSocket(webSocketIpv6App, "websocket-ipv6", "::1");
#if defined(AISUITE_CODEX_FRONTEND_TLS)
        express::tls::in::WebApp webSocketTlsIpv4App("codex-bridge-wss-ipv4");
        express::tls::in6::WebApp webSocketTlsIpv6App("codex-bridge-wss-ipv6");
        listenWebSocket(webSocketTlsIpv4App, "wss-ipv4", "127.0.0.1");
        listenWebSocket(webSocketTlsIpv6App, "wss-ipv6", "::1");
#endif
#endif

        core::file::File output;
        const StdioServer stdio("codex-bridge-stdio", bridge, std::size_t(maximumFrameBytes));
        configure(stdio.getConfig(), true);
        configureStdio(stdio, output);
        bool failed = false;
        stdio.setOnDisconnect([&failed](auto* connection) {
            const int error = connection->getDisconnectError();
            if (error != 0 && error != EPIPE && error != ECONNRESET) {
                failed = true;
            }
            core::SNodeC::stop();
        });
        core::EventReceiver::atNextTick([&] {
            if (core::SNodeC::state() == core::State::RUNNING) {
                auto* config = stdio.getConfig();
                if (config->Instance::getDisabled()) {
                    provider.start();
                } else {
                    const int outputFd = output.getFd() >= 0 ? output.getFd() : config->Local::getOutputFd();
                    stdio.attach(config->Local::getInputFd(), outputFd, [&](const auto& address, const core::socket::State& state) {
                        reportListener("stdio", address, state);
                        if (state == core::socket::State::OK) {
                            provider.start();
                        } else {
                            failed = true;
                            core::SNodeC::stop();
                        }
                    });
                }
            }
        });
        result = core::SNodeC::start();
        provider.stop();
        if (failed || provider.failed()) {
            result = 1;
        }
    } catch (const std::exception& e) {
        std::cerr << "codex-bridge: " << e.what() << '\n';
        result = 1;
    }
    return result;
}
