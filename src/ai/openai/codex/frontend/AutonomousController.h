/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#pragma once

#include "ai/agent/Observation.h"
#include "ai/openai/codex/frontend/CodexBridge.h"

#include <cstdint>
#include <string>

namespace ai::openai::codex::frontend {
    class AutonomousController {
    public:
        AutonomousController();
        ~AutonomousController();
        AutonomousController(const AutonomousController&) = delete;
        AutonomousController& operator=(const AutonomousController&) = delete;

        void configure(agent::ObservationBinding binding, std::string instructions, int readyDescriptor = 0);
        CodexBridge& bridge();
        bool ready() const;
        bool notifyReady();
        std::uint64_t failedRefusals() const;
        void stop();

    private:
        CodexBridge sdk_{{}};
        agent::ObservationBinding binding_;
        std::string instructions_;
        bool claiming_ = false;
        int descriptor_ = 0;
    };
} // namespace ai::openai::codex::frontend
