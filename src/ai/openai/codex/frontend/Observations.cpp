/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/Observations.h"

#include "ai/openai/codex/frontend/CodexBridge.h"

#include <algorithm>
#include <chrono>
#include <nlohmann/json.hpp>
#include <utility>

namespace ai::openai::codex::frontend {
    namespace {
        using Json = nlohmann::json;
        using namespace generated::client_requests;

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
        receiver_ = std::move(receiver);
    }

    void Observations::changed(const agent::Observation* observation) {
        if (receiver_) {
            receiver_(status_, observation);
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
        if (status_.active() || disabled) {
            ++epoch_;
            timer_.cancel();
            if (held_) {
                ++status_.dropped;
                held_.reset();
            }
            eventTurn_.clear();
            userSubmission_.clear();
            activeTurn_ = false;
            cancelling_ = false;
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
        if (status_.state == "suspended" && status_.binding.conversation != "new") {
            enable(status_.binding, source_);
        }
    }

    void Observations::enable(agent::ObservationBinding binding, McpSource source) {
        if (status_.active()) {
            invalidate("binding replaced");
        }
        ++epoch_;
        generation_ = sdk_.providerGeneration();
        status_.binding = std::move(binding);
        source_ = std::move(source);
        status_.state = pending_ ? "draining" : "checking";
        status_.reason.clear();
        if (!status_.binding.valid() || source_.server.empty() || source_.operation.empty() || !source_.arguments.is_object() ||
            !source_.classify || !source_.decode) {
            refuse("invalid observation binding");
        } else if (!authorized()) {
            refuse("ready provider and controller required");
        } else if (pending_) {
            changed();
        } else {
            begin();
        }
    }

    template <typename Operation, typename Callback>
    void Observations::request(Json params, Callback callback, McpSource::Classify consuming, bool consequential) {
        if (authorized() && !pending_) {
            pending_ = true;
            sdk_.request<Operation, true>(
                typename Operation::Params(std::move(params)),
                [this, epoch = epoch_, callback = std::move(callback), consuming, consequential](typename Operation::Response& response) {
                    pending_ = false;
                    const auto code = response.jsonRpcErrorCode();
                    const bool lost = (code == -32020 && epoch != epoch_) || code == -32002;
                    if ((consuming || consequential) && lost) {
                        ++status_.uncertain;
                    }
                    if (epoch != epoch_ || !authorized()) {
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
                        } catch (const Json::exception&) {
                            if (consequential) {
                                ++status_.uncertain;
                            }
                            refuse("invalid observation response");
                        }
                    }
                });
        }
    }

    void Observations::begin() {
        status_.state = "checking";
        changed();
        auto& b = status_.binding;
        if (b.conversation == "new") {
            request<ThreadStart>(
                Json::object(),
                [this](const Json& result) {
                    status_.binding.conversation = result.at("thread").at("id").get<std::string>();
                    if (!status_.binding.valid() || status_.binding.conversation == "new") {
                        refuse("missing conversation");
                    } else {
                        discover();
                    }
                },
                nullptr,
                true);
        } else {
            request<ThreadRead>({{"threadId", b.conversation}}, [this](const Json& result) {
                const auto& thread = result.at("thread");
                const auto& type = thread.at("status").at("type");
                if (thread.at("id") != status_.binding.conversation || thread.value("archived", false)) {
                    refuse("conversation unavailable");
                } else if (type == "notLoaded") {
                    request<ThreadResume>({{"threadId", status_.binding.conversation}}, [this](const Json& resumed) {
                        const auto& loaded = resumed.at("thread");
                        if (loaded.at("id") == status_.binding.conversation && loaded.at("status").at("type") == "idle") {
                            discover();
                        } else {
                            refuse("conversation could not be resumed idle");
                        }
                    });
                } else if (type == "idle" || type == "active") {
                    activeTurn_ = type == "active";
                    discover();
                } else {
                    refuse("conversation unavailable");
                }
            });
        }
    }

    void Observations::discover() {
        const auto& b = status_.binding;
        request<McpServerStatusList>({{"threadId", b.conversation}, {"serverName", source_.server}}, [this](const Json& result) {
            const bool found = std::ranges::any_of(result.at("data"), [this](const Json& server) {
                return server.at("name") == source_.server && server.at("tools").contains(source_.operation);
            });
            if (found) {
                checkSource();
            } else {
                refuse(source_.operation + " unavailable");
            }
        });
    }

    Json Observations::tool(std::string name, Json arguments) const {
        return {{"threadId", status_.binding.conversation},
                {"server", source_.server},
                {"tool", std::move(name)},
                {"arguments", std::move(arguments)}};
    }

    void Observations::checkSource() {
        if (const auto prepare = source_.prepare) {
            prepare(
                status_.state == "checking",
                [this](std::string name, Json args, auto callback) {
                    request<McpServerToolCall>(tool(std::move(name), std::move(args)), std::move(callback));
                },
                [this](std::string error) {
                    if (error.empty()) {
                        wait();
                    } else {
                        refuse(std::move(error));
                    }
                });
        } else {
            wait();
        }
    }

    void Observations::wait() {
        if (authorized() && !pending_ && !held_) {
            status_.state = "receiving";
            request<McpServerToolCall>(
                tool(source_.operation, source_.arguments),
                [this](const Json& result) {
                    receive(result);
                },
                source_.classify);
            changed();
        }
    }

    void Observations::receive(const Json& result) {
        const auto& b = status_.binding;
        const auto outcome = source_.classify(result);
        if (outcome.timeout) {
            ++status_.timeouts;
            checkSource();
        } else if (outcome.document) {
            agent::Observation observation{source_.server, {}, 0, outcome.document->dump()};
            std::string rejection;
            if (observation.content.size() > static_cast<std::size_t>(b.maxBytes)) {
                rejection = "size limit";
            } else {
                rejection = source_.decode(*outcome.document, observation);
                const auto now = nowMs();
                if (rejection.empty() && (observation.receivedMs > now || observation.receivedMs < now - b.maxAgeMs)) {
                    rejection = "outside observation lifetime";
                }
            }
            if (!status_.admit(std::move(rejection))) {
                rearm();
            } else {
                status_.state = "processing";
                const auto epoch = epoch_;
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
                                if (!pending_) {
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
        if (authorized() && held_ && !pending_) {
            if (activeTurn_ || cancelling_) {
                defer();
            } else {
                // A fresh read also covers a turn submitted before this binding was enabled.
                request<ThreadRead>({{"threadId", status_.binding.conversation}}, [this](const Json& result) {
                    const auto& thread = result.at("thread");
                    const auto& type = thread.at("status").at("type");
                    if (thread.at("id") != status_.binding.conversation || (type != "idle" && type != "active")) {
                        refuse("conversation unavailable");
                    } else if (!held_) {
                        rearm();
                    } else if (type == "active" || activeTurn_ || cancelling_) {
                        defer();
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
        status_.reason = cancelling_ ? "cancelling" : "active turn";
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
            Json output{{"namespace", source_.server}, {"name", source_.operation}, {"output", observation.content}};
            if (b.policy == "context") {
                output["type"] = "function_call_output";
                request<ThreadInjectItems>(
                    {{"threadId", b.conversation}, {"items", Json::array({std::move(output)})}},
                    [this](const Json&) {
                        ++status_.inserted;
                        rearm();
                    },
                    nullptr,
                    true);
            } else {
                request<TurnStart>(
                    {{"threadId", b.conversation}, {"input", Json::array()}, {"toolOutput", std::move(output)}},
                    [this](const Json& result) {
                        eventTurn_ = result.at("turn").at("id").get<std::string>();
                        activeTurn_ = true;
                        ++status_.started;
                        rearm();
                    },
                    nullptr,
                    true);
            }
        }
    }

    void Observations::submitting(const Json& message) {
        if (authorized() && message.contains("params") && message.at("params").is_object() &&
            message.at("params").value("threadId", Json()) == status_.binding.conversation) {
            const auto method = message.value("method", "");
            if (method == "turn/start" || method == "turn/interrupt") {
                userSubmission_ = protocol::jsonRpcIdKey(message).value_or("");
                if (method == "turn/interrupt") {
                    cancelling_ = true;
                } else {
                    activeTurn_ = true;
                }
            } else if (method == "thread/archive" || method == "thread/unsubscribe") {
                invalidate("conversation closing");
            }
        }
    }

    void Observations::submitted(const Json& message) {
        if (!userSubmission_.empty() && protocol::jsonRpcIdKey(message) == userSubmission_) {
            userSubmission_.clear();
            if (message.contains("error")) {
                invalidate("user turn operation refused, reconcile conversation");
            }
        }
    }

    void Observations::lifecycle(const Json& message) {
        if (authorized() && message.contains("params") && message.at("params").is_object()) {
            const auto& params = message.at("params");
            const auto method = message.value("method", "");
            if (params.value("threadId", Json()) == status_.binding.conversation) {
                if (method == "thread/closed" || method == "thread/archived") {
                    invalidate("conversation unavailable");
                } else if (method == "turn/started") {
                    activeTurn_ = true;
                } else if (method == "thread/status/changed") {
                    const auto type =
                        params.contains("status") && params.at("status").is_object() ? params.at("status").value("type", Json()) : Json();
                    if (type == "active") {
                        activeTurn_ = true;
                    } else if (type != "idle") {
                        invalidate("conversation unavailable");
                    }
                } else if (method == "turn/completed" && params.contains("turn") && params.at("turn").is_object()) {
                    const auto& turn = params.at("turn");
                    if (!eventTurn_.empty() && turn.value("id", "") == eventTurn_) {
                        if (turn.value("status", "") == "completed") {
                            ++status_.completed;
                        } else {
                            ++status_.interrupted;
                        }
                        eventTurn_.clear();
                    }
                    activeTurn_ = false;
                    cancelling_ = false;
                    changed();
                    disposition();
                }
            }
        }
    }
} // namespace ai::openai::codex::frontend
