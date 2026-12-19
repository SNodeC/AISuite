/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#ifndef AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H
#define AI_OPENAI_CODEX_FRONTEND_OBSERVATIONS_H

#include "ai/agent/Observation.h"

#include <core/timer/Timer.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>

namespace ai::openai::codex::frontend {
    class CodexBridge;

    struct McpSource {
        using Json = nlohmann::json;
        using Call = std::function<void(std::string, Json, std::function<void(const Json&)>)>;
        using Ready = std::function<void(std::string)>;

        // Borrow the document from this response only. No document and no timeout means failure.
        struct Result {
            const Json* document = nullptr;
            bool timeout = false;
        };
        using Classify = Result (*)(const Json&) noexcept;

        std::string server;
        std::string operation;
        Json arguments;
        // Use Call and Ready only inline or inside a callback issued through Call.
        std::function<void(bool, Call, Ready)> prepare;
        Classify classify = nullptr;
        // Decode metadata only. The server identity and admitted serialization belong to Observations.
        std::function<std::string(const Json&, std::string& id, std::int64_t& receivedMs)> decode;
    };

    class Observations {
    public:
        ~Observations();
        void onChange(agent::ObservationReceiver receiver);
        void enable(agent::ObservationBinding binding, McpSource source);
        void enable(agent::ObservationBinding binding, McpSource source, std::string developerInstructions);
        bool specialized() const;
        void suspend();
        void resume();
        void disable();
        const agent::ObservationStatus& status() const;

    private:
        friend class CodexBridge;
        explicit Observations(CodexBridge& sdk);
        struct Reception : McpSource {
            std::string instructions;
            bool specialized = false;
        };
        void bind(agent::ObservationBinding binding, std::shared_ptr<Reception> source);
        bool created(const std::string& id);
        void invalidate(std::string reason, bool disabled = false);
        void refuse(std::string reason);
        void changed(const agent::Observation* observation = nullptr);
        void authority();
        void disconnected();
        void lifecycle(const nlohmann::json& message);
        using Turn = std::pair<std::string, std::string>; // Conversation and turn within the current provider
        struct Terminals {
            std::map<std::string, std::string> outcomes;
            std::size_t capacity = 0;
            bool overflow = false;
        };
        void submitted(const std::string& conversation, const nlohmann::json& message, const Terminals* early, bool event, bool retired);
        void finished(const std::string& status);
        template <typename Operation, typename Callback>
        void request(nlohmann::json params, Callback callback, McpSource::Classify consuming = nullptr);
        void begin();
        void discover();
        void checkSource();
        nlohmann::json tool(std::string name, nlohmann::json arguments) const;
        void receive(const nlohmann::json& result);
        void rearm();
        void disposition(bool freshRead = false);
        void submit();
        bool authorized() const;

        CodexBridge& sdk_;
        agent::ObservationStatus status_;
        std::shared_ptr<Reception> source_;
        std::shared_ptr<agent::ObservationReceiver> receiver_;
        std::uint64_t epoch_ = 0;
        std::uint64_t generation_ = 0;
        enum class Pending { None, Request, Creation };
        Pending pending_ = Pending::None;
        std::uint64_t activityRevision_ = 0;
        bool threadActive_ = false;
        bool creationUnresolved_ = false;
        struct ThreadTurns {
            std::map<std::string, bool> live; // True while cancellation is pending
            std::string lastTerminal;
        };
        std::optional<Turn> eventTurn_;
        std::map<std::string, ThreadTurns> turns_; // Retired on closure, archival or provider loss
        std::optional<agent::Observation> held_;
        core::timer::Timer timer_;
    };
} // namespace ai::openai::codex::frontend
#endif
