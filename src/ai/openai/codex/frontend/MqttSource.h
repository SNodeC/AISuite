/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AI_OPENAI_CODEX_FRONTEND_MQTTSOURCE_H
#define AI_OPENAI_CODEX_FRONTEND_MQTTSOURCE_H

#include <string>

namespace ai::openai::codex::frontend {
    struct McpSource;

    struct MqttSource {
        std::string server;
        std::string topic;
        int waitMs = 5000;
        bool retained = false;

        static constexpr int minWait = 250, maxWait = 10000;
        McpSource reception() const;
    };
} // namespace ai::openai::codex::frontend
#endif
