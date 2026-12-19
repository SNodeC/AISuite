/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/MqttSource.h"

#include "ai/openai/codex/frontend/Observations.h"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <ranges>
#include <utils/base64.h>

namespace ai::openai::codex::frontend {
    namespace {
        using Json = nlohmann::json;

        bool validMessage(const Json& message, const std::string& topic) {
            const auto& payload = message.at("payload").get_ref<const std::string&>();
            const auto encoding = message.at("encoding");
            bool valid = message.at("topic") == topic && message.at("id").is_number_integer() && message.at("id") > 0 &&
                         message.at("receivedMs").is_number_integer() && message.at("receivedMs") > 0 &&
                         message.at("bytes").is_number_integer() && message.at("qos").is_number_integer() && message.at("qos") >= 0 &&
                         message.at("qos") <= 2 && message.at("retained").is_boolean() && message.at("dup").is_boolean();
            if (valid && encoding == "base64" && std::ranges::all_of(payload, [](unsigned char ch) {
                    return ch < 128;
                })) {
                const auto bytes = base64::base64_decode(payload);
                valid = message.at("bytes") == bytes.size() &&
                        payload == base64::base64_encode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
            } else {
                valid = valid && encoding == "utf8" && message.at("bytes") == payload.size();
            }
            return valid;
        }

        void interest(const std::string& topic, bool initial, const McpSource::Call& call, const McpSource::Ready& ready) {
            call("mqtt_subscriptions", Json::object(), [topic, initial, call, ready](const Json& result) {
                const auto& subscriptions = result.at("subscriptions");
                const auto found = std::ranges::find_if(subscriptions, [&](const Json& entry) {
                    return entry.at("filter") == topic && entry.at("desired") == true;
                });
                if (!subscriptions.is_array()) {
                    ready("invalid subscription inventory");
                } else if (found == subscriptions.end() && !initial) {
                    ready("subscription withdrawn");
                } else if (found == subscriptions.end()) {
                    call("mqtt_subscribe", {{"filter", topic}}, [ready](const Json& grant) {
                        ready(grant.at("status") == "acknowledged" ? "" : "subscription not acknowledged");
                    });
                } else {
                    ready(found->at("state") == "active" ? "" : "subscription unavailable");
                }
            });
        }
    } // namespace

    McpSource MqttSource::reception() const {
        McpSource source;
        if (!topic.empty() && topic.size() <= 256 && topic.find_first_of("+#") == std::string::npos &&
            topic.find('\0') == std::string::npos && waitMs >= minWait && waitMs <= maxWait) {
            source.server = server;
            source.operation = "mqtt_wait";
            source.arguments = {{"filter", topic}, {"timeoutMs", waitMs}};
            source.prepare = [topic = topic](bool initial, McpSource::Call call, McpSource::Ready ready) {
                call("mqtt_status", Json::object(), [topic, initial, call, ready](const Json& result) {
                    if (result.at("connected") != true) {
                        ready("broker disconnected");
                    } else if (result.at("waits") != 0) {
                        ready("consumer already waiting");
                    } else {
                        interest(topic, initial, call, ready);
                    }
                });
            };
            source.classify = [](const Json& result) noexcept {
                McpSource::Result outcome;
                const auto status = result.find("status");
                if (status != result.end()) {
                    outcome.timeout = *status == "timeout";
                    if (*status == "message" && result.contains("message")) {
                        outcome.document = &result.at("message");
                    }
                }
                return outcome;
            };
            source.decode = [topic = topic, retained = retained](const Json& message, std::string& id, std::int64_t& receivedMs) {
                std::string rejection;
                if (!validMessage(message, topic)) {
                    rejection = "invalid observation or topic";
                } else if (!retained && message.at("retained") == true) {
                    rejection = "retained";
                } else {
                    id = message.at("id").dump();
                    receivedMs = message.at("receivedMs");
                }
                return rejection;
            };
        }
        return source;
    }
} // namespace ai::openai::codex::frontend
