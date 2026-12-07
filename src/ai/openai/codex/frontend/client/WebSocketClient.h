/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef AI_OPENAI_CODEX_FRONTEND_CLIENT_WEBSOCKETCLIENT_H
#define AI_OPENAI_CODEX_FRONTEND_CLIENT_WEBSOCKETCLIENT_H

#include "core/socket/stream/SocketContextFactory.h"
#include "net/config/ConfigInstance.h"
#include "web/http/client/Client.h"
#include "web/http/client/Request.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace ai::openai::codex::frontend::client {

    class ClientConnection;
    class WebSocketSubProtocol;

    class WebSocketBinding {
    public:
        WebSocketBinding(ClientConnection& connection, std::size_t maximumFrameBytes);
        ~WebSocketBinding();

        WebSocketBinding(const WebSocketBinding&) = delete;
        WebSocketBinding& operator=(const WebSocketBinding&) = delete;

        void beginUpgrade(const std::shared_ptr<web::http::client::MasterRequest>& request,
                          std::string endpoint = "/codex");
        void httpDisconnected(const std::shared_ptr<web::http::client::MasterRequest>& request) noexcept;
        void shutdown() noexcept;
        bool connected() const noexcept;

    private:
        friend class WebSocketSubProtocol;

        ClientConnection& connection_;
        WebSocketSubProtocol* active_ = nullptr;
        std::size_t maximumFrameBytes_;
        bool upgradeCommitted_ = false;
    };

    class WebSocketHttpSocketContextFactory final : public core::socket::stream::SocketContextFactory {
    public:
        using MasterRequest = web::http::client::MasterRequest;

        WebSocketHttpSocketContextFactory(
            const std::function<void(const std::shared_ptr<MasterRequest>&)>& onHttpConnected,
            const std::function<void(const std::shared_ptr<MasterRequest>&)>& onHttpDisconnected,
            const std::function<net::config::ConfigInstance&()>& getConfigInstance,
            std::shared_ptr<WebSocketBinding> binding);

        core::socket::stream::SocketContext* create(core::socket::stream::SocketConnection* socketConnection) override;

    private:
        std::function<void(const std::shared_ptr<MasterRequest>&)> onHttpConnected_;
        std::function<void(const std::shared_ptr<MasterRequest>&)> onHttpDisconnected_;
        net::config::ConfigInstance& configInstance_;
        std::shared_ptr<WebSocketBinding> binding_;
    };

    template <template <typename SocketContextFactoryT, typename... Args> typename SocketClientT>
    using WebSocketHttpClient =
        web::http::client::Client<SocketClientT, WebSocketHttpSocketContextFactory, std::shared_ptr<WebSocketBinding>>;

    void linkWebSocketClient();

} // namespace ai::openai::codex::frontend::client

#endif
