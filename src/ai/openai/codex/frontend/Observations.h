/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H
#define AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H

#include "ai/agent/Observation.h"

#include <core/timer/Timer.h>
#include <nlohmann/json_fwd.hpp>
#include <optional>

namespace ai::openai::codex::frontend {
    class CodexBridge;

    class Observations {
    public:
        ~Observations();
        void onChange(agent::ObservationReceiver receiver);
        void enable(agent::ObservationBinding binding);
        void suspend();
        void resume();
        void disable();
        const agent::ObservationStatus& status() const;
        nlohmann::json report() const;

    private:
        friend class CodexBridge;
        explicit Observations(CodexBridge& sdk);
        void invalidate(std::string reason, bool disabled = false);
        void refuse(std::string reason);
        void changed(const agent::Observation* observation = nullptr);
        void authority();
        void lifecycle(const nlohmann::json& message);
        void submitting(const nlohmann::json& message);
        void submitted(const nlohmann::json& message);
        template <typename Operation, typename Callback>
        void request(nlohmann::json params, Callback callback, bool consuming = false, bool consequential = false);
        void begin();
        void discover();
        void checkSource();
        void interest();
        void wait();
        void receive(const nlohmann::json& result);
        void rearm();
        void disposition();
        void submit();
        void defer();
        bool authorized() const;

        CodexBridge& sdk_;
        agent::ObservationStatus status_;
        agent::ObservationReceiver receiver_;
        std::uint64_t epoch_ = 0;
        std::uint64_t generation_ = 0;
        bool pending_ = false;
        bool activeTurn_ = false;
        bool cancelling_ = false;
        std::string eventTurn_;
        std::string userSubmission_;
        std::optional<agent::Observation> held_;
        core::timer::Timer timer_;
    };
} // namespace ai::openai::codex::frontend
#endif
