/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/Observations.h"

#include "ai/openai/codex/frontend/CodexBridge.h"

#include <algorithm>
#include <chrono>
#include <nlohmann/json.hpp>
#include <utility>
#include <utils/base64.h>

namespace ai::openai::codex::frontend {
    namespace {
        using Json = nlohmann::json;
        using namespace generated::client_requests;

        std::int64_t nowMs() {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }

        bool validMessage(const Json& message, const agent::ObservationBinding& binding) {
            const auto& payload = message.at("payload").get_ref<const std::string&>();
            const auto encoding = message.at("encoding");
            bool valid = message.at("topic") == binding.source.topic && message.at("id").is_number_integer() && message.at("id") > 0 &&
                         message.at("receivedMs").is_number_integer() && message.at("receivedMs") > 0 &&
                         message.at("bytes").is_number_integer() && message.at("qos").is_number_integer() && message.at("qos") >= 0 &&
                         message.at("qos") <= 2 && message.at("retained").is_boolean() && message.at("dup").is_boolean();
            if (valid && encoding == "base64" && std::ranges::all_of(payload, [](unsigned char ch) {
                    return ch < 128;
                })) {
                const auto bytes = base64::base64_decode(payload);
                valid = message.at("bytes") == bytes.size() &&
                        payload == base64::base64_encode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
            } else {
                valid = valid && encoding == "utf8" && message.at("bytes") == payload.size();
            }
            return valid;
        }

        Json tool(const agent::ObservationBinding& binding, std::string name, Json args = Json::object()) {
            return {{"threadId", binding.conversation},
                    {"server", binding.source.server},
                    {"tool", std::move(name)},
                    {"arguments", std::move(args)}};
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

    Json Observations::report() const {
        const auto& b = status_.binding;
        return {{"kind", "client.observations"},
                {"state", status_.state},
                {"reason", status_.reason},
                {"controller", sdk_.isController()},
                {"providerReady", sdk_.providerReady()},
                {"conversation", b.conversation},
                {"server", b.source.server},
                {"topic", b.source.topic},
                {"waitMs", b.source.waitMs},
                {"retained", b.source.retained},
                {"policy", b.policy},
                {"maxBytes", b.maxBytes},
                {"maxAgeMs", b.maxAgeMs},
                {"intervalMs", b.intervalMs},
                {"accepted", status_.accepted},
                {"stale", status_.stale},
                {"dropped", status_.dropped},
                {"refused", status_.refused},
                {"uncertain", status_.uncertain},
                {"timeouts", status_.timeouts},
                {"deferred", status_.deferred},
                {"inserted", status_.inserted},
                {"started", status_.started},
                {"completed", status_.completed},
                {"interrupted", status_.interrupted}};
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
            enable(status_.binding);
        }
    }

    void Observations::enable(agent::ObservationBinding binding) {
        if (status_.active()) {
            invalidate("binding replaced");
        }
        ++epoch_;
        generation_ = sdk_.providerGeneration();
        status_.binding = std::move(binding);
        status_.state = pending_ ? "draining" : "checking";
        status_.reason.clear();
        if (!status_.binding.valid()) {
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
    void Observations::request(Json params, Callback callback, bool consuming, bool consequential) {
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
                            response.getPayload().at("structuredContent").contains("message")) {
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
                                    refuse("MQTTMCP tool failure");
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
                false,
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
        request<McpServerStatusList>({{"threadId", b.conversation}, {"serverName", b.source.server}}, [this](const Json& result) {
            const bool found = std::ranges::any_of(result.at("data"), [this](const Json& server) {
                return server.at("name") == status_.binding.source.server && server.at("tools").contains("mqtt_wait");
            });
            if (found) {
                checkSource();
            } else {
                refuse("mqtt_wait unavailable");
            }
        });
    }

    void Observations::checkSource() {
        request<McpServerToolCall>(tool(status_.binding, "mqtt_status"), [this](const Json& result) {
            if (result.at("connected") != true) {
                refuse("broker disconnected");
            } else if (result.at("waits") != 0) {
                refuse("consumer already waiting");
            } else {
                interest();
            }
        });
    }

    void Observations::interest() {
        request<McpServerToolCall>(tool(status_.binding, "mqtt_subscriptions"), [this](const Json& result) {
            const auto& b = status_.binding;
            const auto& subscriptions = result.at("subscriptions");
            const auto found = std::ranges::find_if(subscriptions, [&](const Json& entry) {
                return entry.at("filter") == b.source.topic && entry.at("desired") == true;
            });
            if (!subscriptions.is_array()) {
                refuse("invalid subscription inventory");
            } else if (found == subscriptions.end() && status_.state != "checking") {
                refuse("subscription withdrawn");
            } else if (found == subscriptions.end()) {
                request<McpServerToolCall>(tool(b, "mqtt_subscribe", {{"filter", b.source.topic}}), [this](const Json& grant) {
                    if (grant.at("status") == "acknowledged") {
                        wait();
                    } else {
                        refuse("subscription not acknowledged");
                    }
                });
            } else if (found->at("state") == "active") {
                wait();
            } else {
                refuse("subscription unavailable");
            }
        });
    }

    void Observations::wait() {
        if (authorized() && !pending_ && !held_) {
            const auto& b = status_.binding;
            status_.state = "receiving";
            request<McpServerToolCall>(
                tool(b, "mqtt_wait", {{"filter", b.source.topic}, {"timeoutMs", b.source.waitMs}}),
                [this](const Json& result) {
                    receive(result);
                },
                true);
            changed();
        }
    }

    void Observations::receive(const Json& result) {
        const auto& b = status_.binding;
        if (result.at("status") == "timeout") {
            ++status_.timeouts;
            checkSource();
        } else if (result.at("status") == "message") {
            const auto& message = result.at("message");
            auto content = message.dump();
            std::string rejection;
            if (content.size() > static_cast<std::size_t>(b.maxBytes)) {
                rejection = "size limit";
            } else if (!validMessage(message, b)) {
                rejection = "invalid observation or topic";
            } else if (!b.source.retained && message.at("retained") == true) {
                rejection = "retained";
            } else if (message.at("receivedMs") > nowMs() || message.at("receivedMs") < nowMs() - b.maxAgeMs) {
                rejection = "outside observation lifetime";
            }
            if (!status_.admit(std::move(rejection))) {
                rearm();
            } else {
                status_.state = "processing";
                agent::Observation observation{b.source.server, message.at("id").dump(), message.at("receivedMs"), std::move(content)};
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
            refuse("invalid mqtt_wait outcome");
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
            Json output{{"namespace", observation.source}, {"name", "mqtt_wait"}, {"output", observation.content}};
            if (b.policy == "context") {
                output["type"] = "function_call_output";
                request<ThreadInjectItems>(
                    {{"threadId", b.conversation}, {"items", Json::array({std::move(output)})}},
                    [this](const Json&) {
                        ++status_.inserted;
                        rearm();
                    },
                    false,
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
                    false,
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
