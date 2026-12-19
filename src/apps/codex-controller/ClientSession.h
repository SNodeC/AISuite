/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#ifndef APPS_CODEX_CONTROLLER_CLIENTSESSION_H
#define APPS_CODEX_CONTROLLER_CLIENTSESSION_H

#include "apps/codex-controller/CommandParser.h"

#include <cstdint>
#include <functional>
#include <nlohmann/json_fwd.hpp>
#include <string>

namespace ai::openai::codex::frontend {
    class CodexBridge;
}

namespace apps::codex_controller {

    class Presenter;
    class Configuration;

    class ClientSession {
    public:
        ClientSession(ai::openai::codex::frontend::CodexBridge& sdk,
                      Presenter& presenter,
                      const Configuration& configuration,
                      std::function<void()> reconnect,
                      std::function<void()> quit);

        ~ClientSession();
        bool failed() const;
        bool starting() const;
        void fail(std::string message);
        void execute(ParsedCommand command);

    private:
        template <typename Response>
        void reportError(Response& response) {
            if (!response) {
                reportSdkError(response.jsonRpcErrorMessage().value_or("app-server request failed"));
            }
        }

        void reportSdkError(std::string message);
        void prompt(PromptCommand command);
        void skills(std::string cwd, PromptCommand command);
        void submit(PromptCommand command, std::string path = {}, std::string workspace = {});
        bool current(std::uint64_t grant);
        std::uint64_t grant_ = 0;
        void startup(const nlohmann::json& message);
        void ready();
        nlohmann::json eventReport() const;
        void events(const std::string& action);
        const Configuration& configuration_;
        enum class Startup { Enable, Pause, Disarmed, Paused, Done, Failed };
        Startup startup_;
        bool claiming_ = false;

        ai::openai::codex::frontend::CodexBridge& sdk_;
        Presenter& presenter_;
        std::function<void()> reconnect_;
        std::function<void()> quit_;
    };

} // namespace apps::codex_controller

#endif
