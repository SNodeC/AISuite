/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/frontend/client/StreamSocketContext.h"

#include "core/socket/stream/SocketContext.h"

#include <array>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

namespace core::socket::stream {
    class SocketConnection;
}

namespace ai::openai::codex::frontend::client {

    StreamSocketContext::StreamSocketContext(core::socket::stream::SocketConnection* socketConnection,
                                             ClientConnection& connection,
                                             std::size_t maximumFrameBytes)
        : core::socket::stream::SocketContext(socketConnection)
        , connection_(connection)
        , framer_(maximumFrameBytes)
        , maximumFrameBytes_(maximumFrameBytes)
        , attached_(connection_.attach(*this)) {
        if (!attached_) {
            disconnecting_ = true;
        }
    }

    StreamSocketContext::~StreamSocketContext() {
        detachFromClient("bridge stream context destroyed");
    }

    SendResult StreamSocketContext::send(const nlohmann::json& message) {
        auto result = SendResult::Unavailable;
        if (!disconnecting_ && getSocketConnection() != nullptr) {
            try {
                const std::string frame = protocol::JsonLineFramer::encode(message, maximumFrameBytes_);
                const std::size_t queued = getTotalQueued();
                sendToPeer(frame);
                if (getTotalQueued() - queued == frame.size()) {
                    result = SendResult::Accepted;
                }
            } catch (const nlohmann::json::exception&) {
                result = SendResult::Refused;
            } catch (const std::length_error&) {
                result = SendResult::Refused;
            }
        }

        return result;
    }

    void StreamSocketContext::close(std::string_view reason) noexcept {
        if (disconnecting_) {
            return;
        }
        disconnecting_ = true;
        std::clog << "codex-frontend: closing stream reason=" << reason << '\n';
        try {
            core::socket::stream::SocketContext::close();
        } catch (...) {
        }
    }

    void StreamSocketContext::onConnected() {
        if (!attached_) {
            close("another frontend transport is already active");
            return;
        }
        connection_.connected(*this);
    }

    void StreamSocketContext::onDisconnected() {
        disconnecting_ = true;
        detachFromClient("bridge stream disconnected");
    }

    std::size_t StreamSocketContext::onReceivedFromPeer() {
        std::array<char, 16U * 1024U> bytes{};
        const std::size_t size = readFromPeer(bytes.data(), bytes.size());
        if (size == 0 || disconnecting_) {
            return size;
        }
        const bool accepted = framer_.consume(
            std::string_view(bytes.data(), size),
            [this](nlohmann::json message) {
                if (!disconnecting_) {
                    connection_.receive(*this, std::move(message));
                }
            },
            [this](std::string reason) {
                connection_.failed(*this, std::move(reason));
            });
        if (!accepted) {
            close("invalid or oversized bridge JSONL frame");
        }
        return size;
    }

    bool StreamSocketContext::onSignal(int signal) {
        static_cast<void>(signal);
        connection_.shutdown();
        return true;
    }

    void StreamSocketContext::detachFromClient(std::string reason) noexcept {
        if (attached_) {
            attached_ = false;
            framer_.reset();
            connection_.detach(*this, std::move(reason));
        }
    }

} // namespace ai::openai::codex::frontend::client
