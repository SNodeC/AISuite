/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/Observations.h"

#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <nlohmann/json.hpp>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace ai::openai::codex::frontend {
    namespace {
        using Json = nlohmann::json;
        using namespace generated::client_requests;

        // Qualified against both model request paths. Count the complete compact UTF-8 document.
        constexpr std::size_t MaxDocumentBytes = 8192;

        std::int64_t nowMs() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
    } // namespace

    Observations::Observations(CodexBridge& sdk)
        : sdk_(sdk) {
    }

    Observations::~Observations() {
        timer_.cancel();
    }

    const agent::ObservationStatus& Observations::status() const {
        return status_;
    }

    void Observations::onChange(agent::ObservationReceiver receiver) {
        receiver_ = receiver ? std::make_shared<agent::ObservationReceiver>(std::move(receiver)) : nullptr;
    }

    void Observations::changed(const agent::Observation* observation) {
        try {
            if (const auto receiver = receiver_) {
                const auto snapshot = status_;
                (*receiver)(snapshot, observation);
            }
        } catch (...) {
            std::clog << "codex-frontend: observation callback failed\n";
        }
    }

    bool Observations::authorized() const {
        return status_.active() && sdk_.connectionId() && sdk_.isController() && sdk_.providerReady() &&
               sdk_.providerGeneration() == generation_;
    }

    void Observations::authority() {
        if (status_.active() && !authorized()) {
            invalidate(sdk_.isController() ? "provider unavailable" : "controller lost");
        }
    }

    void Observations::invalidate(std::string reason, bool disabled) {
        if (status_.active() || (disabled && status_.state != "disabled") || (reason == "user" && status_.reason == "binding replaced")) {
            ++epoch_;
            timer_.cancel();
            status_.dropped += held_.has_value();
            held_.reset();
            // A sender may retire this grant inline, before handing off an unseen target.
            for (auto& [key, request] : sdk_.pending_) {
                if (!request.interrupt.empty() && !request.handedOff &&
                    (!turns_.contains(request.conversation) || !turns_.at(request.conversation).live.contains(request.interrupt))) {
                    request.interrupt.clear();
                }
            }
            activityRevision_ = 0;
            threadActive_ = false;
            status_.state = disabled ? "disabled" : "suspended";
            const bool unresolved = creationUnresolved_ && reason != "binding replaced";
            status_.reason = unresolved ? (disabled ? "creation unresolved" : "creation unresolved, " + reason) : std::move(reason);
            changed();
        }
    }

    void Observations::refuse(std::string reason) {
        ++status_.refused;
        invalidate(std::move(reason));
    }

    void Observations::disable() {
        invalidate({}, true);
    }

    void Observations::suspend() {
        invalidate("user");
    }

    void Observations::resume() {
        if (status_.state == "suspended" && (status_.binding.conversation != "new" || pending_ == Pending::Creation)) {
            bind(status_.binding, source_);
        }
    }

    void Observations::enable(agent::ObservationBinding binding, McpSource source) {
        enable(std::move(binding), std::move(source), {});
    }

    void Observations::enable(agent::ObservationBinding binding, McpSource source, std::string developerInstructions) {
        bind(std::move(binding), std::make_shared<Reception>(Reception{std::move(source), std::move(developerInstructions)}));
    }

    bool Observations::specialized() const {
        return source_ && source_->specialized;
    }

    bool Observations::created(const std::string& id) {
        creationUnresolved_ = id.empty() || id == "new";
        if (!creationUnresolved_) {
            status_.binding.conversation = id;
            source_->specialized = !source_->instructions.empty();
            source_->instructions = {};
        }
        return !creationUnresolved_;
    }

    void Observations::bind(agent::ObservationBinding binding, std::shared_ptr<Reception> source) {
        // The retiring receiver may synchronously replace or disarm the binding.
        const auto next = epoch_ + 1;
        if (status_.active()) {
            invalidate("binding replaced");
        } else {
            ++epoch_;
        }
        if (epoch_ == next) {
            const bool creating = binding.conversation == "new";
            if (pending_ == Pending::Creation &&
                (!creating || binding.workspace != status_.binding.workspace || source->instructions != source_->instructions)) {
                pending_ = Pending::Request;
            }
            if (!creating) {
                source->specialized = binding.conversation == status_.binding.conversation && specialized();
                source->instructions = {};
            }
            generation_ = sdk_.providerGeneration();
            status_.binding = std::move(binding);
            source_ = std::move(source);
            status_.state = pending_ != Pending::None ? "draining" : "checking";
            status_.reason = creationUnresolved_ ? "creation unresolved" : "";
            if (creating && creationUnresolved_) {
                refuse("reconcile the thread ID before re-enabling");
            } else if (creating && !status_.binding.workspace.starts_with('/')) {
                refuse("new conversation requires a separate absolute workspace");
            } else if (!status_.binding.valid() || source_->server.empty() || source_->operation.empty() ||
                       !source_->arguments.is_object() || !source_->classify || !source_->decode) {
                refuse("invalid observation binding");
            } else if (!authorized()) {
                refuse("ready provider and controller required");
            } else if (pending_ != Pending::None) {
                changed();
            } else {
                begin();
            }
        }
    }

    template <typename Operation, typename Callback>
    void Observations::request(Json params, Callback callback, McpSource::Classify consuming) {
        if (authorized() && pending_ == Pending::None) {
            pending_ = std::is_same_v<Operation, ThreadStart> ? Pending::Creation : Pending::Request;
            sdk_.requestTyped<Operation>(
                std::make_optional(std::move(params)),
                [this, epoch = epoch_, callback = std::move(callback), consuming](typename Operation::Response& response) {
                    constexpr bool creation = std::is_same_v<Operation, ThreadStart>;
                    constexpr bool submission = std::is_same_v<Operation, TurnStart> || std::is_same_v<Operation, ThreadInjectItems>;
                    const auto pending = std::exchange(pending_, Pending::None);
                    const auto code = response.jsonRpcErrorCode();
                    const bool lost = (code == -32020 && epoch != epoch_) || code == -32002;
                    status_.uncertain += lost && (consuming || creation || submission);
                    if (creation && lost) {
                        creationUnresolved_ = true;
                        status_.reason = "creation unresolved";
                    }
                    const bool current = epoch == epoch_ && authorized();
                    // A submitted operation can settle after revocation. Only its grant may rearm.
                    if (std::is_same_v<Operation, ThreadInjectItems> && response) {
                        ++status_.inserted;
                    } else if (submission && !response && !current && !lost) {
                        ++status_.refused;
                    }
                    if (!current) {
                        // A disarmed creation still has an identity. Never silently retry it on resume.
                        if constexpr (creation) {
                            if (pending == Pending::Creation || (lost && status_.binding.conversation == "new")) {
                                const bool known = response && created(response.thread().id().value_or(""));
                                if (!known && authorized()) {
                                    refuse("thread/start did not confirm a conversation");
                                }
                            }
                        }
                        if (consuming && response && response.getPayload().contains("structuredContent") &&
                            consuming(response.getPayload().at("structuredContent")).document) {
                            ++status_.stale;
                        }
                        changed();
                        // Only an explicit new grant can have requested a start during drain.
                        if (status_.state == "draining" && authorized()) {
                            begin();
                        }
                    } else if (!response) {
                        refuse(lost                               ? "transport failure, outcome uncertain"
                               : code == -32020 || code == -32021 ? "local transport refused request"
                                                                  : std::string(Operation::method) + " refused");
                    } else if constexpr (submission) {
                        (this->*callback)();
                    } else {
                        try {
                            if constexpr (std::is_same_v<Operation, McpServerToolCall>) {
                                if (response.isError().value_or(false) || !response.structuredContent().is_object()) {
                                    refuse("MCP tool failure");
                                } else {
                                    callback(response.structuredContent());
                                }
                            } else {
                                callback(response.getPayload());
                            }
                        } catch (...) {
                            if (epoch == epoch_ && authorized()) {
                                if constexpr (creation) {
                                    creationUnresolved_ = true;
                                    ++status_.uncertain;
                                }
                                refuse("invalid observation response");
                            }
                        }
                    }
                },
                true);
        }
    }

    void Observations::begin() {
        status_.state = "checking";
        const auto epoch = epoch_;
        changed();
        const auto& b = status_.binding;
        if (epoch == epoch_ && b.conversation == "new") {
            Json params{{"cwd", b.workspace}};
            if (!source_->instructions.empty()) {
                params["developerInstructions"] = source_->instructions;
            }
            request<ThreadStart>(std::move(params), [this](const Json& result) {
                if (!created(result.at("thread").at("id").get<std::string>()) || !status_.binding.valid()) {
                    refuse("missing conversation");
                } else {
                    discover();
                }
            });
        } else if (epoch == epoch_) {
            request<ThreadRead>({{"threadId", b.conversation}}, [this, revision = activityRevision_](const Json& result) {
                const auto& thread = result.at("thread");
                const auto& type = thread.at("status").at("type");
                if (thread.at("id") != status_.binding.conversation || thread.value("archived", false) ||
                    (type != "notLoaded" && type != "idle" && type != "active")) {
                    refuse("conversation unavailable");
                } else if (type == "notLoaded" && revision != activityRevision_) {
                    begin();
                } else if (type == "notLoaded") {
                    request<ThreadResume>({{"threadId", status_.binding.conversation}}, [this, revision](const Json& resumed) {
                        const auto& loaded = resumed.at("thread");
                        const bool match = loaded.at("id") == status_.binding.conversation;
                        if (match && loaded.at("status").at("type") == "idle") {
                            discover();
                        } else if (match && revision != activityRevision_ && loaded.at("status").at("type") == "active") {
                            begin();
                        } else {
                            refuse("conversation could not be resumed idle");
                        }
                    });
                } else {
                    if (revision == activityRevision_) {
                        threadActive_ = type == "active";
                    }
                    discover();
                }
            });
        }
    }

    void Observations::discover() {
        // The authorized start, read or cold resume has confirmed the selected ID before MCP discovery.
        creationUnresolved_ = false;
        status_.reason.clear();
        const auto& b = status_.binding;
        request<McpServerStatusList>({{"threadId", b.conversation}, {"serverName", source_->server}}, [this](const Json& result) {
            const bool found = std::ranges::any_of(result.at("data"), [this](const Json& server) {
                return server.at("name") == source_->server && server.at("tools").contains(source_->operation);
            });
            if (found) {
                checkSource();
            } else {
                refuse(source_->operation + " unavailable");
            }
        });
    }

    Json Observations::tool(std::string name, Json arguments) const {
        return {{"threadId", status_.binding.conversation},
                {"server", source_->server},
                {"tool", std::move(name)},
                {"arguments", std::move(arguments)}};
    }

    void Observations::checkSource() {
        const auto ready = [this, epoch = epoch_](std::string error) {
            if (epoch == epoch_ && authorized()) {
                if (!error.empty()) {
                    refuse(std::move(error));
                } else if (pending_ == Pending::None && !held_) {
                    status_.state = "receiving";
                    request<McpServerToolCall>(
                        tool(source_->operation, source_->arguments),
                        [this](const Json& result) {
                            receive(result);
                        },
                        source_->classify);
                    changed();
                }
            }
        };
        if (const auto source = source_; source->prepare) {
            try {
                source->prepare(
                    status_.state == "checking",
                    [this, epoch = epoch_](std::string name, Json args, auto callback) {
                        if (epoch == epoch_) {
                            request<McpServerToolCall>(tool(std::move(name), std::move(args)), std::move(callback));
                        }
                    },
                    ready);
            } catch (...) {
                ready("invalid observation response");
            }
        } else {
            ready({});
        }
    }

    void Observations::receive(const Json& result) {
        const auto& b = status_.binding;
        const auto source = source_;
        const auto epoch = epoch_;
        const auto outcome = source->classify(result);
        if (outcome.timeout) {
            ++status_.timeouts;
            checkSource();
        } else if (outcome.document) {
            agent::Observation observation{source_->server, {}, 0, outcome.document->dump()};
            std::string rejection;
            if (observation.content.size() > static_cast<std::size_t>(b.maxBytes)) {
                rejection = "size limit";
            } else if (b.policy != "display" && observation.content.size() > MaxDocumentBytes) {
                rejection = "Codex document limit";
            } else {
                rejection = source->decode(*outcome.document, observation.id, observation.receivedMs);
                const auto now = nowMs();
                if (rejection.empty() && (observation.receivedMs > now || observation.receivedMs < now - b.maxAgeMs)) {
                    rejection = "outside observation lifetime";
                }
            }
            if (epoch != epoch_) {
                ++status_.stale;
                changed();
            } else if (!status_.admit(std::move(rejection))) {
                rearm();
            } else {
                status_.state = "processing";
                const bool display = b.policy == "display";
                changed(&observation);
                if (epoch != epoch_ || !authorized()) {
                    if (!display) {
                        ++status_.dropped;
                        changed();
                    }
                } else if (display) {
                    rearm();
                } else {
                    held_ = std::move(observation);
                    const auto remaining = held_->receivedMs + b.maxAgeMs - nowMs();
                    timer_ = core::timer::Timer::singleshotTimer(
                        [this] {
                            held_.reset();
                            ++status_.dropped;
                            status_.reason = "deferred observation expired";
                            if (pending_ == Pending::None) {
                                rearm();
                            }
                        },
                        static_cast<double>(std::max<std::int64_t>(1, remaining)) / 1000.0);
                    disposition();
                }
            }
        } else {
            refuse("invalid reception outcome");
        }
    }

    void Observations::rearm() {
        timer_.cancel();
        status_.state = "cooldown";
        timer_ = core::timer::Timer::singleshotTimer(
            [this] {
                if (authorized()) {
                    checkSource();
                }
            },
            status_.binding.intervalMs / 1000.0);
        changed();
    }

    void Observations::disposition(bool freshRead) {
        if (authorized() && held_ && pending_ == Pending::None) {
            const auto& binding = status_.binding;
            const bool awaitingOutcome = eventTurn_ && (binding.policy == "turn" || eventTurn_->first == binding.conversation);
            const auto turns = turns_.find(binding.conversation);
            bool busy = threadActive_ || awaitingOutcome || (turns != turns_.end() && !turns->second.live.empty());
            bool cancelling = turns != turns_.end() && std::ranges::any_of(turns->second.live | std::views::values, std::identity{});
            for (const auto& [key, request] : sdk_.pending_) {
                if (!request.retired && request.conversation == binding.conversation) {
                    busy = true;
                    cancelling = cancelling || !request.interrupt.empty();
                }
            }
            if (busy) {
                if (status_.state != "deferred") {
                    ++status_.deferred;
                }
                const auto reason = cancelling ? "cancelling" : "active turn";
                if (status_.state != "deferred" || status_.reason != reason) {
                    status_.state = "deferred";
                    status_.reason = reason;
                    changed();
                }
            } else if (freshRead) {
                submit();
            } else {
                request<ThreadRead>({{"threadId", binding.conversation}}, [this, revision = activityRevision_](const Json& result) {
                    const auto& thread = result.at("thread");
                    const auto& type = thread.at("status").at("type");
                    const bool fresh = revision == activityRevision_;
                    if (thread.at("id") != status_.binding.conversation ||
                        (fresh && (thread.value("archived", false) || (type != "idle" && type != "active")))) {
                        refuse("conversation unavailable");
                    } else if (!held_) {
                        rearm();
                    } else {
                        if (fresh) {
                            threadActive_ = type == "active";
                        }
                        disposition(fresh);
                    }
                });
            }
        }
    }

    void Observations::submit() {
        timer_.cancel();
        const auto& b = status_.binding;
        const auto observation = std::move(*held_);
        held_.reset();
        if (nowMs() - observation.receivedMs > b.maxAgeMs) {
            ++status_.dropped;
            status_.reason = "observation expired";
            rearm();
        } else {
            status_.reason.clear();
            Json output{{"namespace", source_->server}, {"name", source_->operation}, {"output", observation.content}};
            if (b.policy == "context") {
                output["type"] = "function_call_output";
                request<ThreadInjectItems>({{"threadId", b.conversation}, {"items", Json::array({std::move(output)})}},
                                           &Observations::rearm);
            } else {
                request<TurnStart>({{"threadId", b.conversation}, {"input", Json::array()}, {"toolOutput", std::move(output)}},
                                   &Observations::rearm);
            }
        }
    }

    void Observations::disconnected() {
        turns_.clear();
        const bool unresolved = std::exchange(eventTurn_, std::nullopt).has_value();
        status_.uncertain += unresolved;
        if (status_.active()) {
            invalidate(sdk_.connectionId() ? "provider disconnected" : "frontend disconnected");
        } else if (unresolved) {
            changed();
        }
    }

    void Observations::submitted(const std::string& conversation, const Json& message, const Terminals* early, bool event, bool retired) {
        const bool current = !retired && authorized() && conversation == status_.binding.conversation;
        if (message.contains("error")) {
            if (current && !event) {
                invalidate("user turn operation refused, reconcile conversation");
            }
        } else if (early) {
            const auto name = TurnStart::Response(message).turn().id().value_or("");
            const auto outcome = early->outcomes.find(name);
            if (event && !name.empty()) {
                ++status_.started;
            }
            if (outcome != early->outcomes.end()) {
                if (event) {
                    finished(outcome->second);
                }
                if (current) {
                    disposition();
                }
            } else if (name.empty() || early->overflow) {
                if (event) {
                    ++status_.uncertain;
                }
                if (current) {
                    invalidate(name.empty() ? "turn identity unavailable" : "turn ordering uncertain");
                }
            } else {
                if (!retired) {
                    turns_[conversation].live.try_emplace(name, false);
                }
                if (event) {
                    eventTurn_.emplace(conversation, name);
                }
            }
        } else if (current) {
            disposition();
        }
    }

    void Observations::finished(const std::string& status) {
        if (status == "completed") {
            ++status_.completed;
        } else if (status == "interrupted") {
            ++status_.interrupted;
        } else if (status == "failed") {
            ++status_.failed;
        } else {
            ++status_.uncertain;
        }
    }

    void Observations::lifecycle(const Json& message) {
        const auto params = message.find("params");
        if (params != message.end() && params->contains("threadId") && params->at("threadId").is_string()) {
            const auto& method = message.at("method");
            const auto& thread = params->at("threadId").get_ref<const std::string&>();
            const auto turn = params->find("turn");
            const auto field = [&](const char* key) {
                return turn != params->end() && turn->contains(key) && turn->at(key).is_string() ? turn->at(key).get<std::string>() : "";
            };
            const auto id = field("id");
            const bool terminal = method == "turn/completed" && !id.empty();
            const bool outcome = terminal && eventTurn_ == Turn{thread, id};
            const bool closed = method == "thread/closed" || method == "thread/archived";
            bool completed = false;
            if (closed || terminal) {
                const auto status = field("status");
                if (closed) {
                    turns_.erase(thread);
                } else {
                    auto& turns = turns_[thread];
                    completed = turns.live.erase(id) != 0 || turns.lastTerminal != id || outcome;
                    turns.lastTerminal = id;
                    if (outcome) {
                        finished(status);
                        eventTurn_.reset();
                    }
                }
                for (auto& [key, request] : sdk_.pending_) {
                    if (thread == request.conversation) {
                        if (closed) {
                            request.retired = true;
                        } else if (const auto& early = request.terminals) {
                            if (early->outcomes.size() < early->capacity) {
                                early->outcomes.try_emplace(id, status);
                            } else if (!early->outcomes.contains(id)) {
                                early->overflow = true;
                            }
                        } else if (request.interrupt == id) {
                            request.interrupt.clear();
                        }
                    }
                }
            }
            if (thread == status_.binding.conversation && authorized()) {
                if (closed) {
                    invalidate("conversation unavailable");
                } else if (method == "turn/started" && !id.empty()) {
                    ++activityRevision_;
                    turns_[thread].live.try_emplace(id, false);
                } else if (method == "thread/status/changed") {
                    const auto status = params->find("status");
                    const auto type = status != params->end() && status->is_object() ? status->value("type", Json()) : Json();
                    if (type == "active" || type == "idle") {
                        ++activityRevision_;
                        threadActive_ = type == "active";
                        if (!threadActive_) {
                            disposition();
                        }
                    } else {
                        invalidate("conversation unavailable");
                    }
                } else if (completed) {
                    ++activityRevision_;
                    threadActive_ = false;
                    disposition();
                }
            } else if (outcome) {
                disposition();
            }
            if (outcome) {
                changed();
            }
        }
    }
} // namespace ai::openai::codex::frontend
