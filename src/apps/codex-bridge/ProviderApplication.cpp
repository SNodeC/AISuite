/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-bridge/ProviderApplication.h"

#include "ai/agent/Runtime.h"
#include "ai/openai/codex/bridge/CodexBridge.h"
#include "ai/openai/codex/protocol/RuntimePaths.h"
#include "ai/openai/codex/provider/StdioAppServer.h"
#include "apps/codex-bridge/Configuration.h"
#include "core/SNodeC.h"
#if defined(AISUITE_MODEL_PROVIDERS)
#include "ai/http/StreamingClient.h"
#include "ai/openai/codex/model/ProviderProfile.h"
#include "ai/openai/codex/model/ResponsesService.h"
#include "ai/providers/anthropic/AnthropicProvider.h"
#endif
#include <cstdlib>

#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
#include "ai/openai/codex/provider/WebSocketAppServer.h"
#include <net/in/stream/legacy/SocketClient.h>
#include <net/in6/stream/legacy/SocketClient.h>
#include <net/un/stream/legacy/SocketClient.h>
#endif

#include "ai/model/Provider.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <exception>
#include <iostream>
#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace apps::codex_bridge {

    namespace codex = ai::openai::codex;

    class ProviderApplication::Runtime : public ai::agent::Runtime {
    public:
        virtual ~Runtime() = default;
        virtual bool start() = 0;
        virtual void stop() noexcept = 0;
        virtual bool connected() const noexcept = 0;
        bool failed() const noexcept {
            return failed_;
        }
        void fail() noexcept {
            if (core::SNodeC::state() == core::State::RUNNING) {
                failed_ = true;
                core::SNodeC::stop();
            }
        }

    private:
        bool failed_ = false;
    };

    namespace {

        class StdioRuntime final : public ProviderApplication::Runtime {
        public:
            StdioRuntime(codex::bridge::CodexBridge& bridge, codex::provider::StdioAppServerOptions configuration)
                : endpoint_(bridge, std::move(configuration)) {
            }

            bool start() override {
                return endpoint_.start();
            }

            void stop() noexcept override {
                endpoint_.stop();
            }

            bool connected() const noexcept override {
                return endpoint_.isConnected();
            }

        private:
            codex::provider::StdioAppServer endpoint_;
        };

#if defined(AISUITE_MODEL_PROVIDERS)
        class ModelRuntime final : public ProviderApplication::Runtime {
        public:
            ModelRuntime(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
                : bridge_(bridge)
                , options_(configuration.stdioAppServerOptions())
                , selection_(configuration.selection())
                , http_(ai::http::makeStreamingClient())
                , provider_(providerConfiguration(configuration), *http_)
                , profile_(provider_.info(), configuration.modelContextWindow())
                , service_(provider_) {
                // Only the local bearer token crosses into the agent process. Do not
                // give provider credentials to tools, child processes or Codex logs.
                options_.environment.emplace_back(configuration.anthropicKeyEnvironment(), "");
            }
            bool start() override {
                service_.listen([this](const std::string& error) {
                    if (stopped_)
                        return;
                    try {
                        if (!error.empty())
                            throw std::runtime_error(error);
                        profile_.configure(options_, selection_.model, service_.baseUrl(), service_.bearerToken());
                        runtime_ = std::make_unique<StdioRuntime>(bridge_, std::move(options_));
                        if (!runtime_->start())
                            throw std::runtime_error("app-server startup failed");
                    } catch (const std::exception& e) {
                        std::cerr << "codex-bridge: " << e.what() << '\n';
                        fail();
                        stop();
                    }
                });
                return !failed();
            }
            void stop() noexcept override {
                stopped_ = true;
                service_.stop();
                if (runtime_)
                    runtime_->stop();
            }
            bool connected() const noexcept override {
                return runtime_ && runtime_->connected();
            }

        private:
            static ai::providers::anthropic::Configuration providerConfiguration(const Configuration& configuration) {
                const auto selected = configuration.selection();
                if (selected.model.empty())
                    throw std::invalid_argument("--model is required with --model-provider anthropic");
                const auto keyName = configuration.anthropicKeyEnvironment();
                if (keyName.empty() || keyName.find('=') != std::string::npos || keyName == "AISUITE_MODEL_TOKEN" ||
                    keyName == "CODEX_HOME")
                    throw std::invalid_argument("invalid Anthropic API key environment variable name");
                const char* key = std::getenv(keyName.c_str());
                if (!key || !*key)
                    throw std::invalid_argument("Anthropic API key environment variable is missing: " + keyName);
                ai::providers::anthropic::Configuration result;
                result.apiKey = key;
                result.baseUrl = configuration.anthropicBaseUrl();
                result.models = {{selected.model, selected.model}};
                result.maximumOutputTokens = configuration.maximumOutputTokens();
                // No lossless Responses representation for signed thinking. Native
                // callers can use it, but this Codex compatibility profile cannot.
                result.thinkingBudgetTokens = 0;
                return result;
            }
            codex::bridge::CodexBridge& bridge_;
            codex::provider::StdioAppServerOptions options_;
            ai::agent::Selection selection_;
            std::unique_ptr<ai::http::StreamingClient> http_;
            ai::providers::anthropic::AnthropicProvider provider_;
            codex::model::ProviderProfile profile_;
            codex::model::ResponsesService service_;
            std::unique_ptr<StdioRuntime> runtime_;
            bool stopped_ = false;
        };
#endif

#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
        class NetworkRuntimeBase : public ProviderApplication::Runtime {
        public:
            NetworkRuntimeBase(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
                : endpoint_(bridge, configuration.maximumFrameBytes()) {
                codex::provider::linkAppServerWebSocketClient();
            }

            bool start() final {
                flow_ = connect();
                return true;
            }

            void stop() noexcept final {
                if (flow_ && core::SNodeC::state() != core::State::RUNNING) {
                    static_cast<void>(flow_->terminateFlow());
                }
                endpoint_.stop();
            }

            bool connected() const noexcept final {
                return endpoint_.isConnected();
            }

        protected:
            using FlowHandle = std::shared_ptr<core::socket::stream::ClientFlowController>;

            codex::provider::WebSocketAppServer& endpoint() noexcept {
                return endpoint_;
            }

        private:
            virtual FlowHandle connect() = 0;

            codex::provider::WebSocketAppServer endpoint_;
            FlowHandle flow_;
        };

        template <typename Client>
        auto connectClient(Client& client, std::string transport) {
            return client.connect([transport = std::move(transport)](const auto& address, core::socket::State state) {
                if (state == core::socket::State::OK) {
                    std::clog << "codex-bridge: app-server " << transport << " connected at " << address.toString() << '\n';
                } else if (state != core::socket::State::DISABLED) {
                    std::cerr << "codex-bridge: app-server " << transport << " connect failed at " << address.toString() << ": "
                              << state.what() << '\n';
                }
            });
        }

        class UnixRuntime final : public NetworkRuntimeBase {
        public:
            UnixRuntime(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
                : NetworkRuntimeBase(bridge, configuration)
                , client_(
                      "codex-bridge-app-server-unix",
                      [this](const auto& request) {
                          endpoint().beginUpgrade(request);
                      },
                      [this](const auto& request) {
                          endpoint().httpDisconnected(request);
                      },
                      endpoint().state()) {
                client_.getConfig()->Remote::setSunPath(codex::protocol::defaultAppServerSocketPath());
                configure();
            }

        private:
            FlowHandle connect() override {
                return connectClient(client_, "Unix WebSocket");
            }

            void configure() {
                client_.getConfig()->Connection::setReadTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setWriteTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setMaximumWriteQueueBytes(DefaultMaximumWriteQueueBytes);
                client_.getConfig()->setRetry(true)->setRetryTimeout(0.05)->setRetryLimit(1);
                client_.getConfig()->setReconnect(true);
            }

            codex::provider::WebSocketHttpClient<net::un::stream::legacy::SocketClient> client_;
        };

        class IPv4Runtime final : public NetworkRuntimeBase {
        public:
            IPv4Runtime(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
                : NetworkRuntimeBase(bridge, configuration)
                , client_(
                      "codex-bridge-app-server-websocket-ipv4",
                      [this](const auto& request) {
                          endpoint().beginUpgrade(request);
                      },
                      [this](const auto& request) {
                          endpoint().httpDisconnected(request);
                      },
                      endpoint().state()) {
                client_.getConfig()->Remote::setHost("127.0.0.1")->setPort(4501);
                configure();
            }

        private:
            FlowHandle connect() override {
                return connectClient(client_, "IPv4 WebSocket");
            }

            void configure() {
                client_.getConfig()->Connection::setReadTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setWriteTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setMaximumWriteQueueBytes(DefaultMaximumWriteQueueBytes);
                client_.getConfig()->setRetry(true)->setRetryTimeout(0.05)->setRetryLimit(1);
                client_.getConfig()->setReconnect(true);
            }

            codex::provider::WebSocketHttpClient<net::in::stream::legacy::SocketClient> client_;
        };

        class IPv6Runtime final : public NetworkRuntimeBase {
        public:
            IPv6Runtime(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
                : NetworkRuntimeBase(bridge, configuration)
                , client_(
                      "codex-bridge-app-server-websocket-ipv6",
                      [this](const auto& request) {
                          endpoint().beginUpgrade(request);
                      },
                      [this](const auto& request) {
                          endpoint().httpDisconnected(request);
                      },
                      endpoint().state()) {
                client_.getConfig()->Remote::setHost("::1")->setPort(4501);
                configure();
            }

        private:
            FlowHandle connect() override {
                return connectClient(client_, "IPv6 WebSocket");
            }

            void configure() {
                client_.getConfig()->Connection::setReadTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setWriteTimeout(utils::Timeval({0, 0}));
                client_.getConfig()->Connection::setMaximumWriteQueueBytes(DefaultMaximumWriteQueueBytes);
                client_.getConfig()->setRetry(true)->setRetryTimeout(0.05)->setRetryLimit(1);
                client_.getConfig()->setReconnect(true);
            }

            codex::provider::WebSocketHttpClient<net::in6::stream::legacy::SocketClient> client_;
        };
#endif

    } // namespace

    ProviderApplication::ProviderApplication(codex::bridge::CodexBridge& bridge, const Configuration& configuration)
        : bridge_(bridge) {
        const auto transport = configuration.appServerTransport();
        if (configuration.selection().provider != "openai") {
#if defined(AISUITE_MODEL_PROVIDERS)
            if (transport != AppServerTransport::Stdio) {
                throw std::invalid_argument("AISuite model providers require the owned stdio app-server runtime");
            }
            runtime_ = std::make_unique<ModelRuntime>(bridge, configuration);
#else
            throw std::invalid_argument("Anthropic provider support is disabled in this build");
#endif
        } else {
            switch (transport) {
                case AppServerTransport::Stdio:
                    runtime_ = std::make_unique<StdioRuntime>(bridge, configuration.stdioAppServerOptions());
                    break;
#if defined(AISUITE_CODEX_FRONTEND_WEBSOCKET)
                case AppServerTransport::Unix:
                    runtime_ = std::make_unique<UnixRuntime>(bridge, configuration);
                    break;
                case AppServerTransport::WebSocketIPv4:
                    runtime_ = std::make_unique<IPv4Runtime>(bridge, configuration);
                    break;
                case AppServerTransport::WebSocketIPv6:
                    runtime_ = std::make_unique<IPv6Runtime>(bridge, configuration);
                    break;
#else
                case AppServerTransport::Unix:
                case AppServerTransport::WebSocketIPv4:
                case AppServerTransport::WebSocketIPv6:
                    throw std::runtime_error("selected app-server transport requires SNode.C WebSocket client support");
#endif
            }
        }
        bridge_.onProviderLifecycle([this, transport](bool connected) {
            if (connected) {
                initialize();
            } else if (transport == AppServerTransport::Stdio) {
                runtime_->fail();
            } else if (runtime_->connected()) {
                // A failed terminal response retires the WebSocket while preserving the external service and reconnect policy.
                runtime_->stop();
            }
        });
    }

    ProviderApplication::~ProviderApplication() {
        bridge_.onProviderLifecycle({});
        stop();
    }

    bool ProviderApplication::failed() const noexcept {
        return runtime_ && runtime_->failed();
    }

    void ProviderApplication::start() {
        if (!runtime_->start()) {
            std::cerr << "codex-bridge: app-server startup failed\n";
            runtime_->fail();
        }
    }

    void ProviderApplication::stop() noexcept {
        if (runtime_) {
            runtime_->stop();
        }
    }

    void ProviderApplication::initialize() {
        using Initialize = codex::generated::client_requests::Initialize;
        Initialize::Params parameters({
            {"clientInfo", {{"name", "codex_bridge"}, {"title", "Codex Bridge"}, {"version", "0.6.0"}}},
            {"capabilities", {{"experimentalApi", true}, {"requestAttestation", false}}},
        });
        bridge_.initialize(parameters, [this, generation = bridge_.providerGeneration()](Initialize::Response& response) {
            const bool currentGeneration = generation == bridge_.providerGeneration();
            if (currentGeneration && !response) {
                std::cerr << "codex-bridge: app-server initialize failed: " << response.jsonRpcErrorMessage().value_or("unknown error")
                          << '\n';
            }
            const bool connected = currentGeneration && runtime_->connected();
            if (connected && (!response || !bridge_.initialized())) {
                if (response) {
                    std::cerr << "codex-bridge: app-server initialized notification was rejected\n";
                }
                runtime_->fail();
            } else if (connected) {
                bridge_.setAppServerReady();
            }
        });
    }

} // namespace apps::codex_bridge
