/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/AutonomousController.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ai::openai::codex::frontend {
    AutonomousController::AutonomousController() {
        sdk_.failedRefusals_ = 0;
        sdk_.onBridgeEvent([this](const auto& event) {
            const auto kind = event.value("kind", "");
            auto& observations = sdk_.observations();
            const auto& status = observations.status();
            if (kind == "bridge.connection" || sdk_.isController() || sdk_.controllerConnectionId() ||
                event.value("code", "") == "controller-claim-rejected") {
                claiming_ = false;
            }

            if (sdk_.providerReady() && sdk_.isController() && status.recoverable() &&
                (kind == "bridge.provider" || kind == "bridge.controller")) {
                if (observations.pending_ == Observations::Pending::None) {
                    observations.enable(status.binding, observations.labels_, observations.instructions_);
                } else {
                    // The same provider may still settle a request after controller handover.
                    observations.status_.state = "draining";
                }
            } else if (kind == "bridge.controller" && !claiming_ && !sdk_.controllerConnectionId() && status.recoverable()) {
                claiming_ = true;
                if (!sdk_.claimController()) {
                    claiming_ = false;
                }
            }
        });
    }

    AutonomousController::~AutonomousController() {
        stop();
    }

    void AutonomousController::configure(agent::ObservationBinding binding, std::string instructions, int readyDescriptor) {
        auto& observations = sdk_.observations();
        observations.status_.binding = std::move(binding);
        observations.instructions_ = std::move(instructions);
        observations.status_.state = "suspended";
        observations.changed();
        if (readyDescriptor) {
            struct stat info{};
            const int flags = ::fcntl(readyDescriptor, F_GETFL);
            if (readyDescriptor < 3 || flags < 0 || (flags & O_ACCMODE) == O_RDONLY || ::fstat(readyDescriptor, &info) ||
                !(S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)) || ::fcntl(readyDescriptor, F_SETFD, FD_CLOEXEC) ||
                ::fcntl(readyDescriptor, F_SETFL, flags | O_NONBLOCK)) {
                throw std::invalid_argument("invalid ready descriptor");
            }
            descriptor_ = readyDescriptor;
        }
    }

    CodexBridge& AutonomousController::bridge() {
        return sdk_;
    }

    bool AutonomousController::ready() const {
        return sdk_.observations_.status().state == "ready";
    }

    bool AutonomousController::notifyReady() {
        bool notified = ready();
        if (notified && descriptor_) {
            notified = ::write(descriptor_, "ready\n", 6) == 6;
            ::close(std::exchange(descriptor_, 0));
        }

        return notified;
    }

    std::uint64_t AutonomousController::failedRefusals() const {
        return *sdk_.failedRefusals_;
    }

    void AutonomousController::stop() {
        if (descriptor_) {
            ::close(std::exchange(descriptor_, 0));
        }
        if (sdk_.observations().status().state != "disabled") {
            sdk_.observations().disable();
            if (sdk_.isController()) {
                try {
                    sdk_.releaseController();
                } catch (...) {
                    // A throwing sender has already disconnected and retired the grant.
                }
            }
        }
    }
} // namespace ai::openai::codex::frontend
