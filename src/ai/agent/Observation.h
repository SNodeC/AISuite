/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AISUITE_AI_AGENT_OBSERVATION_H
#define AISUITE_AI_AGENT_OBSERVATION_H

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace ai::agent {
    struct MqttSource {
        std::string server;
        std::string topic;
        int waitMs = 5000;
        bool retained = false;
    };

    struct ObservationBinding {
        std::string conversation;
        MqttSource source;
        std::string policy = "display";
        int maxBytes = 8192;
        int maxAgeMs = 60000;
        int intervalMs = 1000;

        static constexpr int minWait = 250, maxWait = 10000;
        static constexpr int minInterval = 100, maxInterval = 3600000;
        static constexpr int minSize = 256, maxSize = 65536;
        static constexpr int minAge = 1000, maxAge = 86400000;

        bool valid() const {
            return !conversation.empty() && !source.server.empty() && !source.topic.empty() && source.topic.size() <= 256 &&
                   source.topic.find_first_of("+#") == std::string::npos && source.topic.find('\0') == std::string::npos &&
                   (policy == "display" || policy == "context" || policy == "turn") && source.waitMs >= minWait &&
                   source.waitMs <= maxWait && intervalMs >= minInterval && intervalMs <= maxInterval && maxBytes >= minSize &&
                   maxBytes <= maxSize && maxAgeMs >= minAge && maxAgeMs <= maxAge;
        }
    };

    // Content is the complete source document, never a prompt or a role.
    struct Observation {
        std::string source;
        std::string id;
        std::int64_t receivedMs;
        std::string content;
    };

    struct ObservationStatus {
        ObservationBinding binding;
        std::string state = "disabled";
        std::string reason;
        std::uint64_t accepted = 0;
        std::uint64_t dropped = 0;
        std::uint64_t stale = 0;
        std::uint64_t uncertain = 0;
        std::uint64_t refused = 0;
        std::uint64_t timeouts = 0;
        std::uint64_t deferred = 0;
        std::uint64_t inserted = 0;
        std::uint64_t started = 0;
        std::uint64_t completed = 0;
        std::uint64_t interrupted = 0;

        bool admit(std::string rejection) {
            reason = std::move(rejection);
            if (reason.empty()) {
                ++accepted;
            } else {
                ++dropped;
            }
            return reason.empty();
        }

        bool active() const {
            return state != "disabled" && state != "suspended";
        }
    };

    using ObservationReceiver = std::function<void(const ObservationStatus&, const Observation*)>;
} // namespace ai::agent
#endif
