/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/AutonomousController.h"

#include "ai/openai/codex/frontend/Observations.h"

#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <unistd.h>
#include <utility>

namespace ai::openai::codex::frontend {
    AutonomousController::AutonomousController() {
        sdk_.failedRefusals_ = 0;
        sdk_.onBridgeEvent([this](const auto& event) {
            const auto kind = event.value("kind", "");
            auto& observations = sdk_.observations();
            const auto& status = observations.status();
            const bool shared = event.contains("autonomousConnectionIds");
            if (kind == "bridge.connection" || sdk_.hasObservationControl() || event.value("code", "") == "controller-claim-rejected") {
                claiming_ = false;
            }

            if (!binding_.conversation.empty() && observations.recoverable_ && !status.creationUnresolved &&
                (kind == "bridge.provider" || kind == "bridge.controller")) {
                if (!status.binding.conversation.empty() && status.binding.conversation != "new") {
                    binding_.conversation = status.binding.conversation;
                    instructions_.clear();
                }

                if (sdk_.providerReady() && sdk_.hasObservationControl() && !status.active()) {
                    observations.enable(binding_, observations.labels_, instructions_);
                } else if (kind == "bridge.controller" && !claiming_ && !sdk_.hasObservationControl() &&
                           (shared || !sdk_.controllerConnectionId())) {
                    claiming_ = true;
                    const bool sent =
                        shared ? sdk_.sendBridgeCommand(
                                     {{"kind", "bridge.controller"}, {"action", "claimAutonomous"}, {"threadId", binding_.conversation}})
                               : sdk_.claimController();
                    if (!sent) {
                        claiming_ = false;
                    }
                }
            }
        });
    }

    AutonomousController::~AutonomousController() {
        stop();
    }

    void AutonomousController::configure(agent::ObservationBinding binding, std::string instructions, int readyDescriptor) {
        binding_ = std::move(binding);
        instructions_ = std::move(instructions);
        descriptor_ = readyDescriptor;
        if (descriptor_ && (descriptor_ < 3 || ::fcntl(descriptor_, F_SETFL, ::fcntl(descriptor_, F_GETFL) | O_NONBLOCK) < 0)) {
            throw std::invalid_argument("invalid ready descriptor");
        }
    }

    CodexBridge& AutonomousController::bridge() {
        return sdk_;
    }

    bool AutonomousController::ready() const {
        return sdk_.observations_.status().state == "ready";
    }

    bool AutonomousController::notifyReady() {
        return ready() && (!descriptor_ || ::write(std::exchange(descriptor_, 0), "ready\n", 6) == 6);
    }

    std::uint64_t AutonomousController::failedRefusals() const {
        return *sdk_.failedRefusals_;
    }

    void AutonomousController::stop() {
        if (!binding_.conversation.empty()) {
            binding_.conversation.clear();
            sdk_.observations().disable();
            if (sdk_.hasObservationControl()) {
                try {
                    sdk_.releaseController();
                } catch (...) {
                    // A throwing sender has already disconnected and retired the grant.
                }
            }
        }
    }
} // namespace ai::openai::codex::frontend
