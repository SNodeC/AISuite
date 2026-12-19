/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef AI_OPENAI_CODEX_FRONTEND_STREAMSOCKETCONTEXT_H
#define AI_OPENAI_CODEX_FRONTEND_STREAMSOCKETCONTEXT_H

#include "ai/openai/codex/bridge/Endpoint.h"
#include "ai/openai/codex/protocol/JsonLineFramer.h"
#include "core/socket/stream/SocketContext.h"

#include <cstddef>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>

namespace ai::openai::codex::bridge {
    class CodexBridge;
}

namespace core::socket::stream {
    class SocketConnection;
}

namespace ai::openai::codex::frontend {

    class StreamSocketContext final
        : public core::socket::stream::SocketContext
        , public bridge::FrontendEndpoint {
    public:
        StreamSocketContext(core::socket::stream::SocketConnection* socketConnection,
                            bridge::CodexBridge& bridge,
                            std::size_t maximumFrameBytes);
        ~StreamSocketContext() override;

        bool send(const nlohmann::json& message) override;
        void close(std::string_view reason) override;

    private:
        using core::socket::stream::SocketContext::close;

        void onConnected() override;
        void onDisconnected() override;
        std::size_t onReceivedFromPeer() override;
        bool onSignal(int signum) override;

        bridge::CodexBridge& bridge_;
        protocol::JsonLineFramer framer_;
        std::string connectionId_;
        std::size_t maximumFrameBytes_;
        bool disconnecting_ = false;
    };

} // namespace ai::openai::codex::frontend

#endif
