/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AISUITE_AI_AGENT_OBSERVATION_H
#define AISUITE_AI_AGENT_OBSERVATION_H

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace ai::agent {
    struct ObservationBinding {
        std::string conversation;
        std::string policy = "display";
        int maxBytes = 8192;
        int maxAgeMs = 60000;
        int intervalMs = 1000;
        std::string workspace = {};

        int capacity = 1;

        static constexpr int maxCapacity = 1024;
        static constexpr int minInterval = 100, maxInterval = 3600000;
        static constexpr int minSize = 256, maxSize = 65536;
        static constexpr int minAge = 1000, maxAge = 86400000;

        bool valid() const {
            return !conversation.empty() && (policy == "display" || policy == "context" || policy == "turn") && intervalMs >= minInterval &&
                   intervalMs <= maxInterval && maxBytes >= minSize && maxBytes <= maxSize && maxAgeMs >= minAge && maxAgeMs <= maxAge &&
                   capacity >= 0 && capacity <= maxCapacity;
        }
    };

    using SourceId = std::uint64_t;
    struct SourceLabel {
        std::string nameSpace;
        std::string name;
    };

    using SourceLabels = std::map<SourceId, SourceLabel>;
    using ObservationClock = std::chrono::steady_clock;
    enum class Admission { Rejected, Displaced, Accepted, Replaced };

    struct Observation {
        SourceId source;
        std::uint64_t sequence;
        std::int64_t receivedMs;
        ObservationClock::time_point received;
        std::string content;
    };

    struct ObservationStatus {
        ObservationBinding binding;
        std::string state = "disabled";
        std::string reason;
        std::uint64_t generation = 0;
        std::uint64_t uncertainOperations = 0;
        bool creationUnresolved = false;
        bool ownerSuspended = false;
        std::string failure;

        bool recoverable() const {
            return state == "suspended" && !ownerSuspended && !creationUnresolved && failure.empty();
        }

        std::uint64_t offered = 0, rejected = 0, displaced = 0, expired = 0, discarded = 0;
        std::uint64_t displayed = 0, inserted = 0, started = 0, refused = 0, uncertain = 0;
        std::uint64_t queued = 0, inFlight = 0;
        std::uint64_t completed = 0, failed = 0, interrupted = 0, unresolved = 0, running = 0;

        bool active() const {
            return state != "disabled" && state != "suspended";
        }
    };

    using ObservationReceiver = std::function<void(const ObservationStatus&, const Observation*)>;
} // namespace ai::agent
#endif
