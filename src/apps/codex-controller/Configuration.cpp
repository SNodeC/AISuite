/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-controller/Configuration.h"

#include "utils/SubCommand.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <system_error>

namespace apps::codex_controller {

    Configuration::Configuration(utils::SubCommand* parent)
        : utils::SubCommand(parent, this, "Applications") {
        instructions_ = setConfigurable(
            addOption("--instructions-file", "Local UTF-8 Markdown for new conversations only", "PATH", std::string{}, CLI::Validator{}),
            true);
        jsonOutput_ = setConfigurable(addFlag("--json", "Emit one compact JSON object per stdout line", "", CLI::Validator{}), true);
        maximumFrameBytes_ = setConfigurable(addOption("--bridge-maximum-frame-bytes",
                                                       "Maximum encoded bridge envelope size",
                                                       "BYTES",
                                                       DefaultMaximumFrameBytes,
                                                       CLI::PositiveNumber),
                                             true);
        webSocketEndpoint_ = setConfigurable(addOption("--bridge-websocket-endpoint",
                                                       "HTTP path used for a Codex bridge WebSocket connection",
                                                       "PATH",
                                                       std::string{"/codex"},
                                                       CLI::Validator{}),
                                             true);
    }

    Configuration::~Configuration() = default;

    std::string Configuration::instructions(std::string& error) const {
        std::string text;
        const auto path = instructions_->as<std::string>();
        if (!path.empty() || instructions_->count()) {
            std::error_code ec;
            const auto size = std::filesystem::file_size(path, ec);
            if (ec || !std::filesystem::is_regular_file(path, ec)) {
                error = "expected a readable regular file";
            } else if (size > maximumFrameBytes() || size > text.max_size()) {
                error = "exceeds the bridge frame limit";
            } else {
                std::ifstream file(path, std::ios::binary);
                text.resize(static_cast<std::string::size_type>(size));
                if (!file.read(text.data(), static_cast<std::streamsize>(size)) || file.peek() != EOF || file.bad()) {
                    error = "could not read a stable file";
                } else if (text.find_first_not_of(" \t\r\n\f\v") == std::string::npos || text.find('\0') != std::string::npos) {
                    error = "expected nonempty Markdown without NUL bytes";
                } else {
                    try {
                        if (nlohmann::json(text).dump().size() > maximumFrameBytes()) {
                            error = "encoded text exceeds the bridge frame limit";
                        }
                    } catch (const nlohmann::json::type_error&) {
                        error = "expected UTF-8 Markdown";
                    }
                }
            }
            if (!error.empty()) {
                error = "--instructions-file " + path + ": " + error;
            }
        }
        return text;
    }

    bool Configuration::jsonOutput() const {
        return jsonOutput_->as<bool>();
    }

    std::size_t Configuration::maximumFrameBytes() const {
        return maximumFrameBytes_->as<std::size_t>();
    }

    std::string Configuration::webSocketEndpoint() const {
        return webSocketEndpoint_->as<std::string>();
    }

} // namespace apps::codex_controller
