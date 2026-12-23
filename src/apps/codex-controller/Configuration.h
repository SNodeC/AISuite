/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef APPS_CODEX_CONTROLLER_CONFIGURATION_H
#define APPS_CODEX_CONTROLLER_CONFIGURATION_H

#include "utils/SubCommand.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace apps::codex_controller {

    inline constexpr std::size_t DefaultMaximumFrameBytes = 64U * 1024U * 1024U;
    inline constexpr std::size_t DefaultMaximumWriteQueueBytes = 128U * 1024U * 1024U;

    class Configuration final : public utils::SubCommand {
    public:
        constexpr static std::string_view NAME{"codex-controller"};
        constexpr static std::string_view DESCRIPTION{"Codex controller and observer"};

        explicit Configuration(utils::SubCommand* parent);
        ~Configuration() override;

        std::string instructions(std::string& error) const;
        bool jsonOutput() const;
        std::size_t maximumFrameBytes() const;
        std::string webSocketEndpoint() const;

    private:
        CLI::Option* instructions_ = nullptr;
        CLI::Option* jsonOutput_ = nullptr;
        CLI::Option* maximumFrameBytes_ = nullptr;
        CLI::Option* webSocketEndpoint_ = nullptr;
    };

} // namespace apps::codex_controller

#endif
