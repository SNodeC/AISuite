/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/Observations.h"

#include "ai/openai/codex/frontend/CodexBridge.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <nlohmann/json.hpp>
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
            std::clog << "codex-bridge-client: observation callback failed\n";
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
            if (held_) {
                ++status_.dropped;
                held_.reset();
            }
            turns_.clear();
            activityRevision_ = 0;
            threadActive_ = false;
            status_.state = disabled ? "disabled" : "suspended";
            status_.reason = std::move(reason);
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
        bind(std::move(binding), std::make_shared<McpSource>(std::move(source)));
    }

    void Observations::bind(agent::ObservationBinding binding, std::shared_ptr<McpSource> source) {
        // The retiring receiver may synchronously replace or disarm the binding.
        const auto next = epoch_ + 1;
        if (status_.active()) {
            invalidate("binding replaced");
        } else {
            ++epoch_;
        }
        if (epoch_ == next) {
            // Reuse an admitted creation only for the same workspace and creation intent.
            if (pending_ == Pending::Creation && (binding.conversation != "new" || binding.workspace != status_.binding.workspace)) {
                pending_ = Pending::Request;
            }
            generation_ = sdk_.providerGeneration();
            status_.binding = std::move(binding);
            source_ = std::move(source);
            status_.state = pending_ != Pending::None ? "draining" : "checking";
            status_.reason.clear();
            if (status_.binding.conversation == "new" && !status_.binding.workspace.starts_with('/')) {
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
                    if ((consuming || creation || submission) && lost) {
                        ++status_.uncertain;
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
                            if (pending == Pending::Creation) {
                                const auto id = response ? response.thread().id().value_or("") : "";
                                if (!id.empty() && id != "new") {
                                    status_.binding.conversation = id;
                                } else if (authorized()) {
                                    refuse("creation unresolved");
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
                        rearm();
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
            request<ThreadStart>({{"cwd", b.workspace}}, [this](const Json& result) {
                status_.binding.conversation = result.at("thread").at("id").get<std::string>();
                if (!status_.binding.valid() || status_.binding.conversation == "new") {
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
                rejection = source->decode(*outcome.document, observation);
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
                changed(&observation);
                if (epoch == epoch_ && authorized()) {
                    if (b.policy == "display") {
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

    void Observations::disposition() {
        if (authorized() && held_ && pending_ == Pending::None) {
            if (busy()) {
                defer();
            } else {
                // A fresh read also covers a turn submitted before this binding was enabled.
                request<ThreadRead>({{"threadId", status_.binding.conversation}}, [this, revision = activityRevision_](const Json& result) {
                    const auto& thread = result.at("thread");
                    const auto& type = thread.at("status").at("type");
                    if (thread.at("id") != status_.binding.conversation || (type != "idle" && type != "active")) {
                        refuse("conversation unavailable");
                    } else if (!held_) {
                        rearm();
                    } else if (busy() || (type == "active" && revision == activityRevision_)) {
                        defer();
                    } else if (type == "active") {
                        disposition();
                    } else {
                        submit();
                    }
                });
            }
        }
    }

    void Observations::defer() {
        if (status_.state != "deferred") {
            ++status_.deferred;
        }
        status_.state = "deferred";
        const bool cancelling = std::ranges::any_of(turns_, [](const auto& turn) {
            return turn.second;
        });
        status_.reason = cancelling ? "cancelling" : "active turn";
        changed();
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
                request<ThreadInjectItems>({{"threadId", b.conversation}, {"items", Json::array({std::move(output)})}}, nullptr);
            } else {
                request<TurnStart>({{"threadId", b.conversation}, {"input", Json::array()}, {"toolOutput", std::move(output)}}, nullptr);
            }
        }
    }

    void Observations::disconnected() {
        const bool unresolved = !eventTurn_.empty();
        if (unresolved) {
            eventTurn_.clear();
            ++status_.uncertain;
        }
        if (status_.active()) {
            invalidate(sdk_.connectionId() ? "provider disconnected" : "frontend disconnected");
        } else if (unresolved) {
            changed();
        }
    }

    bool Observations::busy() const {
        return threadActive_ || !turns_.empty() || std::ranges::any_of(sdk_.pending_, [this](const auto& entry) {
                   return entry.second.conversation == status_.binding.conversation;
               });
    }

    void Observations::submitting(const Json& message) {
        const auto params = message.find("params");
        if (authorized() && params != message.end() && params->is_object() &&
            params->value("threadId", Json()) == status_.binding.conversation) {
            const auto& method = message.at("method");
            if (method == "turn/interrupt") {
                const auto id = params->value("turnId", "");
                // Only before the first lifecycle event can the interrupt itself identify an unobserved turn.
                if (turns_.contains(id) || (turns_.empty() && activityRevision_ == 0)) {
                    turns_[id] = true;
                }
            } else if (method == "thread/archive" || method == "thread/unsubscribe") {
                invalidate("conversation closing");
            }
        }
    }

    void Observations::submitted(const std::string& conversation, const Json& message, const Terminals* early, bool event) {
        const bool current = authorized() && conversation == status_.binding.conversation;
        if (message.contains("error")) {
            if (current && !event) {
                invalidate("user turn operation refused, reconcile conversation");
            }
        } else if (early) {
            const auto name = TurnStart::Response(message).turn().id().value_or("");
            if (name.empty()) {
                if (event) {
                    ++status_.uncertain;
                }
                if (current) {
                    invalidate("turn identity unavailable");
                }
            } else {
                const auto found = early->outcomes.find(name);
                const bool resolved = found != early->outcomes.end();
                if (event) {
                    ++status_.started;
                    if (resolved) {
                        finished(found->second);
                    } else if (early->overflow) {
                        ++status_.uncertain;
                    } else {
                        if (!eventTurn_.empty()) {
                            ++status_.uncertain;
                        }
                        eventTurn_ = name;
                        eventConversation_ = conversation;
                    }
                }
                if (current && resolved) {
                    turns_.erase(name);
                    disposition();
                } else if (current && early->overflow) {
                    invalidate("turn ordering uncertain");
                } else if (current) {
                    turns_.try_emplace(name, false);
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
        if (params != message.end() && params->is_object()) {
            const auto& method = message.at("method");
            const auto thread = params->value("threadId", Json());
            const auto turn = params->find("turn");
            const auto field = [&](const char* key) {
                return turn != params->end() && turn->contains(key) && turn->at(key).is_string() ? turn->at(key).get<std::string>() : "";
            };
            const auto id = field("id");
            const bool terminal = method == "turn/completed" && !id.empty();
            const bool outcome = terminal && thread == eventConversation_ && !eventTurn_.empty() && id == eventTurn_;
            if (terminal) {
                const auto status = field("status");
                if (outcome) {
                    finished(status);
                    eventTurn_.clear();
                }
                const auto pending = std::ranges::find_if(sdk_.pending_, [&](const auto& entry) {
                    return entry.second.terminals && thread == entry.second.conversation;
                });
                if (pending != sdk_.pending_.end()) {
                    auto& early = *pending->second.terminals;
                    if (early.outcomes.size() < early.capacity) {
                        early.outcomes.emplace(id, status);
                    } else if (!early.outcomes.contains(id)) {
                        early.overflow = true;
                    }
                }
            }
            if (authorized() && thread == status_.binding.conversation) {
                if (method == "thread/closed" || method == "thread/archived") {
                    invalidate("conversation unavailable");
                } else if (method == "turn/started" && !id.empty()) {
                    ++activityRevision_;
                    turns_.try_emplace(id, false);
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
                } else if (terminal && (turns_.erase(id) || turns_.empty())) {
                    ++activityRevision_;
                    threadActive_ = false;
                    disposition();
                }
            }
            if (outcome) {
                changed();
            }
        }
    }
} // namespace ai::openai::codex::frontend
