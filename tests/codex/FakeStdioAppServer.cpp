/*
 * SPDX-License-Identifier: LGPL-3.0-or-later OR MIT
 */

#include <iostream>
#include <map>
#include <nlohmann/detail/json_ref.hpp>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <string_view>
#include <unistd.h>

namespace {
    void trace(std::string_view direction, std::string_view event, const nlohmann::json& message) {
        std::cerr << nlohmann::json{{"trace", "codex.communication"},
                                    {"test", "Provider stdio peer"},
                                    {"boundary", "fake-app-server-process"},
                                    {"direction", direction},
                                    {"event", event},
                                    {"details", message}}
                         .dump()
                  << '\n';
    }
} // namespace

int main() {
    int result = 0;
    std::string line;
    while (result == 0 && std::getline(std::cin, line)) {
        try {
            const nlohmann::json request = nlohmann::json::parse(line);
            trace("bridge-to-provider", "jsonl-request", request);
            const auto method = request.value("method", std::string{});
            if (request.contains("id") && (method == "initialize" || method == "thread/list")) {
                const nlohmann::json payload =
                    method == "initialize"
                        ? nlohmann::json{{"userAgent", "stdio-test"}}
                        : nlohmann::json{{"data", nlohmann::json::array()}, {"nextCursor", "stdio-response"}, {"wire", "stdio-jsonl"}};
                const nlohmann::json response{{"jsonrpc", "2.0"}, {"id", request.at("id")}, {"result", payload}};
                trace("provider-to-bridge", "jsonl-response", response);
                std::cout << response.dump() << '\n' << std::flush;
                if (method == "thread/list") {
                    const nlohmann::json notification{{"jsonrpc", "2.0"},
                                                      {"method", "thread/name/updated"},
                                                      {"params", {{"threadId", "stdio-thread"}, {"threadName", "stdio-provider"}}}};
                    trace("provider-to-bridge", "jsonl-notification", notification);
                    std::cout << notification.dump() << '\n' << std::flush;
                    const auto cursor = request.value("params", nlohmann::json::object()).value("cursor", "");
                    if (cursor.starts_with("exit-")) {
                        std::cout
                            << notification.dump() << '\n'
                            << R"({"jsonrpc":"2.0","method":"turn/completed","params":{"threadId":"t","turn":{"id":"last","status":"completed"}}})"
                            << "\n{\"id\":" << std::flush;
                        if (cursor == "exit-eof") {
                            ::close(STDOUT_FILENO);
                            ::usleep(40000);
                        } else if ((cursor == "exit-descendant" || cursor == "exit-writer") && ::fork() == 0) {
                            if (cursor == "exit-writer") {
                                for (int i = 0; i < 48; ++i) {
                                    std::cout << ' ' << std::flush;
                                    ::usleep(125000);
                                }
                            } else {
                                ::sleep(3);
                            }
                            ::_exit(0);
                        }
                        result = 23;
                    }
                }
            } else if (method != "initialized" || request.contains("id")) {
                result = 2;
            }
        } catch (const nlohmann::json::exception& exception) {
            std::cerr << "fake stdio app-server JSON error: " << exception.what() << '\n';
            result = 3;
        }
    }
    return result;
}
