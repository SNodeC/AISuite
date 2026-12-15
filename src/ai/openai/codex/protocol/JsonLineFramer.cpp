/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "ai/openai/codex/protocol/JsonLineFramer.h"

#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

namespace ai::openai::codex::protocol {

    JsonLineFramer::JsonLineFramer(std::size_t maximumFrameBytes)
        : maximumFrameBytes_(maximumFrameBytes) {
        if (maximumFrameBytes_ == 0) {
            throw std::invalid_argument("maximum JSONL frame size must be greater than zero");
        }
    }

    bool JsonLineFramer::consume(std::string_view bytes, const MessageHandler& onMessage, const ErrorHandler& onError) {
        bool accepted = !failed_;
        if (accepted) {
            // A nonzero offset means a dispatch threw or reentered before scanning the tail.
            const auto scan = bufferOffset_ ? bufferOffset_ : buffer_.size();
            buffer_.append(bytes);
            auto newline = buffer_.find('\n', scan);
            while (accepted && newline != std::string::npos) {
                const auto bytesInLine = newline - bufferOffset_;
                if (bytesInLine > maximumFrameBytes_) {
                    accepted = fail("JSONL frame exceeds configured maximum", onError);
                } else {
                    auto line = std::string_view(buffer_).substr(bufferOffset_, bytesInLine);
                    bufferOffset_ = newline + 1;
                    if (line.ends_with('\r')) {
                        line.remove_suffix(1);
                    }
                    if (!line.empty()) {
                        nlohmann::json message;
                        try {
                            message = nlohmann::json::parse(line);
                        } catch (const nlohmann::json::exception& exception) {
                            accepted = fail(std::string("invalid JSONL frame: ") + exception.what(), onError);
                        }
                        if (accepted) {
                            onMessage(std::move(message));
                        }
                    }
                    newline = buffer_.find('\n', bufferOffset_);
                }
            }
            if (accepted && bufferedBytes() > maximumFrameBytes_) {
                accepted = fail("JSONL frame exceeds configured maximum before delimiter", onError);
            } else if (bufferOffset_) {
                buffer_.erase(0, bufferOffset_);
                bufferOffset_ = 0;
            }
        }
        return accepted;
    }

    void JsonLineFramer::reset() {
        buffer_.clear();
        bufferOffset_ = 0;
        failed_ = false;
    }

    std::size_t JsonLineFramer::maximumFrameBytes() const noexcept {
        return maximumFrameBytes_;
    }

    std::size_t JsonLineFramer::bufferedBytes() const noexcept {
        return buffer_.size() - bufferOffset_;
    }

    bool JsonLineFramer::failed() const noexcept {
        return failed_;
    }

    std::string JsonLineFramer::encode(const nlohmann::json& message, std::size_t maximumFrameBytes) {
        std::string encoded = message.dump();
        if (encoded.size() > maximumFrameBytes) {
            throw std::length_error("serialized JSONL frame exceeds configured maximum");
        }
        encoded.push_back('\n');
        return encoded;
    }

    bool JsonLineFramer::fail(std::string message, const ErrorHandler& onError) {
        failed_ = true;
        buffer_.clear();
        bufferOffset_ = 0;
        if (onError) {
            onError(std::move(message));
        }
        return false;
    }

} // namespace ai::openai::codex::protocol
