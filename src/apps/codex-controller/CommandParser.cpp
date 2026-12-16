/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include "apps/codex-controller/CommandParser.h"

#include "ai/openai/codex/protocol/Envelope.h"

#include <charconv>
#include <cstddef>
#include <map>
#include <nlohmann/detail/json_ref.hpp>
#include <optional>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace apps::codex_controller {

    namespace generated = ai::openai::codex::generated;

    namespace {

        bool isSpace(char value) noexcept {
            return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
        }

        std::string_view trim(std::string_view value) noexcept {
            while (!value.empty() && isSpace(value.front())) {
                value.remove_prefix(1);
            }
            while (!value.empty() && isSpace(value.back())) {
                value.remove_suffix(1);
            }
            return value;
        }

        std::string_view takeWord(std::string_view& value) noexcept {
            value = trim(value);
            std::size_t length = 0;
            while (length < value.size() && !isSpace(value[length])) {
                ++length;
            }
            const std::string_view word = value.substr(0, length);
            value.remove_prefix(length);
            value = trim(value);
            return word;
        }

        CommandParseError error(std::string message) {
            return {std::move(message)};
        }

        std::optional<std::uint64_t> unsignedInteger(std::string_view value) noexcept {
            std::uint64_t result = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
            return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() ? std::optional<std::uint64_t>(result)
                                                                                         : std::nullopt;
        }

        ParsedCommand threadCommand(std::string_view name, std::string_view input) {
            PromptCommand command;
            std::string failure;
            std::unordered_set<std::string> seen;
            bool prompt = false;
            if (name == "resume") {
                const auto id = takeWord(input);
                if (id.empty() || id.starts_with("--")) {
                    failure = "expected a thread ID";
                }
                command.options["threadId"] = id;
            } else if (name == "new") {
                prompt = !input.starts_with("--");
            }
            while (!input.empty() && failure.empty() && !prompt) {
                const auto key = takeWord(input);
                if (key == "--" && name == "new") {
                    prompt = true;
                } else if (!seen.emplace(key).second) {
                    failure = "thread option may only be specified once";
                } else if (key == "--ephemeral" && name != "resume") {
                    command.options["ephemeral"] = true;
                } else {
                    const auto value = takeWord(input);
                    if (value.empty() || value.starts_with("--")) {
                        failure = "thread option requires a value";
                    } else if (key == "--skill" && name == "new") {
                        command.skill = value;
                    } else {
                        const std::string field = key == "--cwd"               ? "cwd"
                                                  : key == "--model"           ? "model"
                                                  : key == "--model-provider"  ? "modelProvider"
                                                  : key == "--approval-policy" ? "approvalPolicy"
                                                  : key == "--sandbox-mode"    ? "sandbox"
                                                                               : "";
                        if (field.empty()) {
                            failure = "unknown thread option";
                        } else {
                            command.options[field] = value;
                        }
                    }
                }
            }
            if (failure.empty() && name == "new" && (!prompt || input.empty())) {
                failure = "expected -- <prompt> after options";
            }
            command.prompt = input;
            ParsedCommand result;
            if (!failure.empty()) {
                result = error(std::string(name) + ": " + failure + ", enter 'help' for command syntax");
            } else if (name == "resume") {
                result = ThreadResumeCommand{generated::v2::ThreadResumeParams(std::move(command.options))};
            } else {
                result = std::move(command);
            }
            return result;
        }

        ParsedCommand turnCommand(std::string_view input) {
            PromptCommand command;
            command.threadId = takeWord(input);
            std::string_view rest = input;
            const auto first = takeWord(rest);
            std::string failure;
            if (first == "--skill") {
                command.skill = takeWord(rest);
                if (command.skill.empty() || command.skill.starts_with("--") || takeWord(rest) != "--") {
                    failure = "usage: turn <thread-id> --skill <name> -- <prompt>";
                }
                input = rest;
            } else if (first == "--" && rest.starts_with("--skill ")) {
                input = rest;
            }
            if (command.threadId.empty() || input.empty()) {
                failure = "usage: turn <thread-id> <prompt>";
            }
            command.prompt = input;
            return failure.empty() ? ParsedCommand(std::move(command)) : ParsedCommand(error(failure));
        }

    } // namespace

    ParsedCommand CommandParser::parse(std::string_view line) const {
        line = trim(line);
        std::string_view remainder = line;
        const std::string_view name = takeWord(remainder);
        ParsedCommand command;
        if (name.empty()) {
            command = NoopCommand{};
        } else if (name == "help") {
            command = remainder.empty() ? ParsedCommand(HelpCommand{}) : ParsedCommand(error("usage: help"));
        } else if (name == "quit") {
            command = remainder.empty() ? ParsedCommand(QuitCommand{}) : ParsedCommand(error("usage: quit"));
        } else if (name == "reconnect") {
            command = remainder.empty() ? ParsedCommand(ReconnectCommand{}) : ParsedCommand(error("usage: reconnect"));
        } else if (name == "watch") {
            const std::string_view value = takeWord(remainder);
            command = remainder.empty() && (value == "on" || value == "off") ? ParsedCommand(WatchCommand{value == "on"})
                                                                             : ParsedCommand(error("usage: watch on|off"));
        } else if (name == "snapshot") {
            command = remainder.empty() ? ParsedCommand(SnapshotCommand{}) : ParsedCommand(error("usage: snapshot"));
        } else if (name == "replay") {
            const std::string_view value = takeWord(remainder);
            const auto sequence = unsignedInteger(value);
            command =
                remainder.empty() && sequence ? ParsedCommand(ReplayCommand{*sequence}) : ParsedCommand(error("usage: replay <sequence>"));
        } else if (name == "acquire") {
            command = remainder.empty() ? ParsedCommand(ControllerAcquireCommand{}) : ParsedCommand(error("usage: acquire"));
        } else if (name == "release") {
            command = remainder.empty() ? ParsedCommand(ControllerReleaseCommand{}) : ParsedCommand(error("usage: release"));
        } else if (name == "threads") {
            command = remainder.empty() ? ParsedCommand(ThreadListCommand{generated::v2::ThreadListParams(nlohmann::json::object())})
                                        : ParsedCommand(error("usage: threads"));
        } else if (name == "skills") {
            const bool valid = remainder.empty() || (takeWord(remainder) == "--cwd" && !remainder.empty());
            command = valid ? ParsedCommand(SkillsCommand{std::string(remainder)}) : ParsedCommand(error("usage: skills [--cwd <path>]"));
        } else if (name == "start" || name == "resume" || name == "new") {
            command = threadCommand(name, remainder);
        } else if (name == "read") {
            const std::string_view threadId = takeWord(remainder);
            command = !threadId.empty() && remainder.empty() ? ParsedCommand(ThreadReadCommand{generated::v2::ThreadReadParams(
                                                                   {{"threadId", std::string(threadId)}, {"includeTurns", true}})})
                                                             : ParsedCommand(error("usage: read <thread-id>"));
        } else if (name == "turn") {
            command = turnCommand(remainder);
        } else if (name == "interrupt") {
            const std::string_view threadId = takeWord(remainder);
            const std::string_view turnId = takeWord(remainder);
            command = !threadId.empty() && !turnId.empty() && remainder.empty()
                          ? ParsedCommand(TurnInterruptCommand{
                                generated::v2::TurnInterruptParams({{"threadId", std::string(threadId)}, {"turnId", std::string(turnId)}})})
                          : ParsedCommand(error("usage: interrupt <thread-id> <turn-id>"));
        } else if (name == "raw") {
            if (remainder.empty()) {
                command = error("usage: raw <json-rpc-message>");
            } else {
                auto message = nlohmann::json::parse(remainder, nullptr, false);
                command = ai::openai::codex::protocol::classifyStrictJsonRpc(message) != ai::openai::codex::protocol::JsonRpcKind::Invalid
                              ? ParsedCommand(RawCommand{std::move(message)})
                              : ParsedCommand(error("raw requires one valid app-server JSON-RPC message"));
            }
        } else if (name == "events") {
            const bool valid =
                remainder == "enable" || remainder == "disable" || remainder == "suspend" || remainder == "resume" || remainder == "status";
            command = valid ? ParsedCommand(EventsCommand{std::string(remainder)})
                            : ParsedCommand(error("usage: events enable|disable|suspend|resume|status"));
        } else {
            command = error("unknown command; enter 'help' for available commands");
        }
        return command;
    }

    std::string CommandParser::helpText() {
        return "Commands:\n"
               "  help\n"
               "  quit\n"
               "  reconnect\n"
               "  snapshot\n"
               "  replay <sequence>\n"
               "  acquire\n"
               "  release\n"
               "  events enable|disable|suspend|resume|status\n"
               "  threads\n"
               "  start [--cwd <path>] [--model <model>]\n"
               "        [--model-provider <provider>] [--approval-policy <policy>]\n"
               "        [--sandbox-mode <mode>] [--ephemeral]\n"
               "  resume <thread-id> [thread-start-options except --ephemeral]\n"
               "  skills [--cwd <path>]\n"
               "  new [thread-start-options] [--skill <name>] -- <prompt>\n"
               "  new <prompt>\n"
               "  read <thread-id>\n"
               "  turn <thread-id> [--skill <name> --] <prompt>\n"
               "  turn <thread-id> -- --skill ...   (literal prompt)\n"
               "  interrupt <thread-id> <turn-id>\n"
               "  raw <json-rpc-message>\n"
               "  watch on|off";
    }

} // namespace apps::codex_controller
