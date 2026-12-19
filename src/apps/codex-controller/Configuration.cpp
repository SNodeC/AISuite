/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-controller/Configuration.h"

#include "ai/openai/codex/protocol/RuntimePaths.h"
#include "utils/Config.h"
#include "utils/SubCommand.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <ranges>
#include <string>
#include <system_error>
#include <vector>

namespace apps::codex_controller {

    Configuration::Configuration(utils::SubCommand* parent)
        : utils::SubCommand(parent, this, "Applications") {
        instructions_ = setConfigurable(
            addOption("--instructions-file", "Local UTF-8 Markdown for new conversations only", "PATH", std::string{}, CLI::Validator{}),
            true);
        events_ = setConfigurable(
            addFlag("--events", "Start authorized observation handling and remain running at EOF", "", CLI::Validator{}), true);
        thread_ =
            setConfigurable(addOption("--event-thread", "Authorized conversation ID or new", "ID", std::string{}, CLI::Validator{}), true);
        workspace_ = setConfigurable(
            addOption(
                "--event-workspace", "Separate absolute working directory for a new conversation", "PATH", std::string{}, CLI::Validator{}),
            true);
        server_ = setConfigurable(addOption("--event-server", "Registered MCP server", "NAME", std::string{}, CLI::Validator{}), true);
        topic_ = setConfigurable(addOption("--event-topic", "Authorized exact MQTT topic", "TOPIC", std::string{}, CLI::Validator{}), true);
        policy_ = setConfigurable(addOption("--event-policy",
                                            "External observation disposition",
                                            "POLICY",
                                            std::string{"display"},
                                            CLI::IsMember({"display", "context", "turn"})),
                                  true);
        const ai::agent::ObservationBinding defaults;
        const ai::openai::codex::frontend::MqttSource mqtt;
        waitMs_ = setConfigurable(addOption("--event-wait-ms", "Consuming wait", "MS", mqtt.waitMs, CLI::Range(mqtt.minWait, mqtt.maxWait)),
                                  true);
        intervalMs_ = setConfigurable(addOption("--event-interval-ms",
                                                "Minimum processing interval",
                                                "MS",
                                                defaults.intervalMs,
                                                CLI::Range(defaults.minInterval, defaults.maxInterval)),
                                      true);
        maxBytes_ = setConfigurable(addOption("--event-max-bytes",
                                              "Maximum serialized observation",
                                              "BYTES",
                                              defaults.maxBytes,
                                              CLI::Range(defaults.minSize, defaults.maxSize)),
                                    true);
        maxAgeMs_ = setConfigurable(addOption("--event-max-age-ms",
                                              "Maximum age including deferral",
                                              "MS",
                                              defaults.maxAgeMs,
                                              CLI::Range(defaults.minAge, defaults.maxAge)),
                                    true);
        retained_ = setConfigurable(addFlag("--event-retained", "Accept retained snapshots", "", CLI::Validator{}), true);
        readyDescriptor_ = setConfigurable(
            addOption("--event-ready-fd", "Notify supervisor when receiving or deliberately disarmed", "FD", 0, CLI::NonNegativeNumber),
            false);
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

    bool Configuration::events() const {
        return events_->as<bool>();
    }

    int Configuration::readyDescriptor() const {
        return readyDescriptor_->as<int>();
    }

    ai::agent::ObservationBinding Configuration::binding() const {
        namespace fs = std::filesystem;
        const auto thread = thread_->as<std::string>();
        fs::path workspace;
        if (thread == "new") {
            std::error_code error;
            const fs::path requested(workspace_->as<std::string>());
            if (requested.is_absolute() && fs::is_directory(requested, error)) {
                workspace = fs::canonical(requested, error);
                const auto separate = [&](const fs::path& directory) {
                    const auto path = fs::weakly_canonical(directory, error);
                    const auto match = std::ranges::mismatch(workspace, path);
                    return !error && match.in1 != workspace.end() && match.in2 != path.end();
                };
                const auto home = std::getenv("HOME");
                const auto configured = std::getenv("CODEX_HOME");
                const fs::path codex = configured && *configured ? fs::path(configured) : fs::path(home ? home : "") / ".codex";
                const auto config = utils::Config::configRoot.getOption("--config-file");
                if (!separate(ai::openai::codex::protocol::runtimeDirectory()) || !separate(codex)) {
                    workspace.clear();
                }
                for (const auto& file : config->results()) {
                    const auto path = fs::absolute(file, error);
                    const auto target = error ? fs::path{} : fs::canonical(path, error);
                    const bool regular = !error && fs::is_regular_file(target, error);
                    if (error || (regular && (!separate(path.parent_path()) || !separate(target.parent_path())))) {
                        workspace.clear();
                    }
                }
            }
        }
        return {.conversation = thread,
                .policy = policy_->as<std::string>(),
                .maxBytes = maxBytes_->as<int>(),
                .maxAgeMs = maxAgeMs_->as<int>(),
                .intervalMs = intervalMs_->as<int>(),
                .workspace = workspace.string()};
    }

    ai::openai::codex::frontend::MqttSource Configuration::source() const {
        return {server_->as<std::string>(), topic_->as<std::string>(), waitMs_->as<int>(), retained_->as<bool>()};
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
