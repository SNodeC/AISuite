/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef APPS_CODEX_CONTROLLER_COMMANDPARSER_H
#define APPS_CODEX_CONTROLLER_COMMANDPARSER_H

#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <cstdint>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <variant>

namespace apps::codex_controller {

    struct NoopCommand {};
    struct HelpCommand {};
    struct QuitCommand {};
    struct ReconnectCommand {};
    struct WatchCommand {
        bool enabled = true;
    };
    struct SnapshotCommand {};
    struct ReplayCommand {
        std::uint64_t sequence = 0;
    };
    struct EventsCommand {
        std::string action;
    };
    struct ControllerAcquireCommand {};
    struct ControllerReleaseCommand {};
    struct ThreadListCommand {
        ai::openai::codex::generated::v2::ThreadListParams parameters;
    };
    struct ThreadResumeCommand {
        ai::openai::codex::generated::v2::ThreadResumeParams parameters;
    };
    struct ThreadReadCommand {
        ai::openai::codex::generated::v2::ThreadReadParams parameters;
    };
    struct TurnInterruptCommand {
        ai::openai::codex::generated::v2::TurnInterruptParams parameters;
    };
    struct RawCommand {
        nlohmann::json message;
    };
    struct SkillsCommand {
        std::string cwd;
    };
    struct PromptCommand {
        std::string threadId;
        std::string prompt;
        std::string skill;
        nlohmann::json options = nlohmann::json::object();
    };
    struct CommandParseError {
        std::string message;
    };

    using ParsedCommand = std::variant<NoopCommand,
                                       HelpCommand,
                                       QuitCommand,
                                       ReconnectCommand,
                                       WatchCommand,
                                       SnapshotCommand,
                                       ReplayCommand,
                                       EventsCommand,
                                       ControllerAcquireCommand,
                                       ControllerReleaseCommand,
                                       ThreadListCommand,
                                       ThreadResumeCommand,
                                       ThreadReadCommand,
                                       TurnInterruptCommand,
                                       RawCommand,
                                       SkillsCommand,
                                       PromptCommand,
                                       CommandParseError>;

    class CommandParser {
    public:
        ParsedCommand parse(std::string_view line) const;
        static std::string helpText();
    };

} // namespace apps::codex_controller

#endif
