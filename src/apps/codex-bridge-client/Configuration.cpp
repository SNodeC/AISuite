/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-bridge-client/Configuration.h"

#include "utils/SubCommand.h"

#include <string>

namespace apps::codex_bridge_client {

    Configuration::Configuration(utils::SubCommand* parent)
        : utils::SubCommand(parent, this, "Applications") {
        events_ = setConfigurable(
            addFlag("--events", "Start authorized observation handling and remain running at EOF", "", CLI::Validator{}), true);
        thread_ =
            setConfigurable(addOption("--event-thread", "Authorized conversation ID or new", "ID", std::string{}, CLI::Validator{}), true);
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
            addOption("--event-ready-fd", "Notify supervisor once reception starts", "FD", 0, CLI::NonNegativeNumber), false);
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

    bool Configuration::events() const {
        return events_->as<bool>();
    }

    int Configuration::readyDescriptor() const {
        return readyDescriptor_->as<int>();
    }

    ai::agent::ObservationBinding Configuration::binding() const {
        return {.conversation = thread_->as<std::string>(),
                .policy = policy_->as<std::string>(),
                .maxBytes = maxBytes_->as<int>(),
                .maxAgeMs = maxAgeMs_->as<int>(),
                .intervalMs = intervalMs_->as<int>()};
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

} // namespace apps::codex_bridge_client
