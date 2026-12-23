/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H
#define AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H

#include "ai/agent/Observation.h"

#include <core/timer/Timer.h>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <utility>

namespace ai::openai::codex::frontend {
    class CodexBridge;

    class Observations {
    public:
        ~Observations();
        void onChange(agent::ObservationReceiver receiver);
        void enable(agent::ObservationBinding binding, agent::SourceLabels labels, std::string developerInstructions = {});
        bool addSource(agent::SourceId id, agent::SourceLabel label);
        void removeSource(agent::SourceId id);
        agent::Admission submit(agent::Observation offer);
        bool specialized() const;
        void suspend();
        void resume();
        void disable();
        const agent::ObservationStatus& status() const;

    private:
        friend class CodexBridge;
        friend class AutonomousController;
        explicit Observations(CodexBridge& sdk, agent::ObservationClock::time_point (*now)());
        using Clock = agent::ObservationClock;
        struct Reservation {
            agent::Observation offer;
            agent::SourceLabel label;
        };

        void invalidate(std::string failure = {}, bool disabled = false);
        void changed();
        void drain();
        bool busy() const;
        void dispatch();
        void ready();
        void notify();
        bool workspace(const nlohmann::json& thread);
        void authority();
        void disconnected();
        void lifecycle(const nlohmann::json& message);
        using Turn = std::pair<std::string, std::string>; // Conversation and turn within the current provider
        struct Terminals {
            std::map<std::string, std::string> outcomes;
            std::size_t capacity = 0;
            bool overflow = false;
        };
        void submitted(const std::string& conversation,
                       const nlohmann::json& message,
                       const Terminals* early,
                       bool event,
                       bool retired,
                       bool staleOrLost);
        void finished(const std::string& status);
        template <typename Operation, typename Callback>
        void request(nlohmann::json params, Callback callback);
        void begin();
        bool authorized() const;

        CodexBridge& sdk_;
        Clock::time_point (*now_)();
        agent::ObservationStatus status_;
        agent::SourceLabels labels_;
        std::string instructions_;
        bool specialized_ = false;
        std::shared_ptr<agent::ObservationReceiver> receiver_;
        std::shared_ptr<int> lifetime_ = std::make_shared<int>();
        bool scheduled_ = false;
        std::uint64_t generation_ = 0;
        enum class Pending { None, Request, Creation, Submission };
        Pending pending_ = Pending::None;
        std::uint64_t activityRevision_ = 0;
        bool threadActive_ = false;

        struct ThreadTurns {
            std::set<std::string> live; // Including acknowledged interrupts awaiting a terminal event
            std::string lastTerminal;
        };
        std::optional<Turn> eventTurn_;
        std::map<std::string, ThreadTurns> turns_; // Retired on closure, archival or provider loss
        std::optional<Reservation> slot_;
        std::deque<Reservation> queue_;
        Clock::time_point next_{};
        core::timer::Timer timer_;
    };
} // namespace ai::openai::codex::frontend
#endif
