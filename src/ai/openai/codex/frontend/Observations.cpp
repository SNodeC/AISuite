/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/openai/codex/frontend/Observations.h"

#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <algorithm>
#include <chrono>
#include <core/EventReceiver.h>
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

        using namespace std::chrono;
        using agent::Admission;
        bool valid(const agent::SourceLabel& label) {
            bool accepted = !label.nameSpace.empty() && !label.name.empty();
            try {
                static_cast<void>(Json::array({label.nameSpace, label.name}).dump());
            } catch (const Json::type_error&) {
                accepted = false;
            }

            return accepted;
        }
    } // namespace

    Observations::Observations(CodexBridge& sdk, Clock::time_point (*now)())
        : sdk_(sdk)
        , now_(now) {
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

    void Observations::changed() {
        if (status_.state == "suspended") {
            status_.reason = status_.ownerSuspended       ? "user"
                             : status_.creationUnresolved ? "creation unresolved"
                             : !status_.failure.empty()   ? status_.failure
                             : !sdk_.isController()       ? "waiting for controller"
                                                          : "waiting for provider";
        }
        status_.queued = queue_.size();
        status_.inFlight = slot_ || pending_ == Pending::Submission;
        status_.running = eventTurn_.has_value();
        if (!scheduled_) {
            scheduled_ = true;
            core::EventReceiver::atNextTick(lifetime_, [this, epoch = status_.generation] {
                scheduled_ = false;
                if (epoch == status_.generation) {
                    drain();
                } else {
                    changed();
                }
            });
        }
    }

    bool Observations::addSource(agent::SourceId id, agent::SourceLabel label) {
        return valid(label) && labels_.emplace(id, std::move(label)).second;
    }

    void Observations::removeSource(agent::SourceId id) {
        labels_.erase(id);
        status_.discarded += std::erase_if(queue_, [id](const Reservation& item) {
            return item.offer.source == id;
        });
        if (slot_ && slot_->offer.source == id) {
            ++status_.discarded;
            slot_.reset();
        }
        changed();
    }

    Admission Observations::submit(agent::Observation offer) {
        ++status_.offered;
        auto result = Admission::Rejected;
        const auto now = now_();
        const auto& binding = status_.binding;
        const auto source = labels_.find(offer.source);
        if (!authorized() || status_.state != "ready" || source == labels_.end() || offer.received > now ||
            offer.received <= now - milliseconds(binding.maxAgeMs) || offer.content.size() > static_cast<std::size_t>(binding.maxBytes) ||
            (binding.policy != "display" && offer.content.size() > MaxDocumentBytes)) {
            ++status_.rejected;
        } else if (!slot_ && queue_.empty() && pending_ == Pending::None && now >= next_ && !busy()) {
            slot_.emplace(std::move(offer), source->second);
            result = Admission::Accepted;
        } else if (!binding.capacity) {
            ++status_.displaced;
            result = Admission::Displaced;
        } else {
            result = Admission::Accepted;
            if (queue_.size() == static_cast<std::size_t>(binding.capacity)) {
                queue_.pop_front();
                ++status_.displaced;
                result = Admission::Replaced;
            }
            queue_.emplace_back(std::move(offer), source->second);
        }
        changed();

        return result;
    }

    bool Observations::authorized() const {
        return status_.active() && sdk_.connectionId() && sdk_.isController() && sdk_.providerReady() &&
               sdk_.providerGeneration() == generation_;
    }

    void Observations::authority() {
        if (status_.active() && !authorized()) {
            invalidate();
        }
    }

    void Observations::invalidate(std::string failure, bool disabled) {
        if (status_.active()) {
            timer_.cancel();
            status_.discarded += queue_.size() + slot_.has_value();
            queue_.clear();
            slot_.reset();
            // A sender may retire this grant inline, before handing off an unseen target.
            for (auto& [key, request] : sdk_.pending_) {
                if (!request.interrupt.empty() && !request.handedOff &&
                    (!turns_.contains(request.conversation) || !turns_.at(request.conversation).live.contains(request.interrupt))) {
                    request.interrupt.clear();
                }
            }
            activityRevision_ = 0;
            threadActive_ = false;
        }
        if (disabled) {
            status_.state = "disabled";
            status_.reason.clear();
        } else if (status_.state != "disabled") {
            status_.state = "suspended";
            if (!failure.empty()) {
                status_.failure = std::move(failure);
            }
        }
        changed();
    }

    void Observations::disable() {
        invalidate({}, true);
    }

    void Observations::suspend() {
        if (status_.state != "disabled") {
            status_.ownerSuspended = true;
            invalidate();
        }
    }

    void Observations::resume() {
        if (status_.state == "suspended") {
            status_.ownerSuspended = false;
            if (sdk_.providerReady() && sdk_.isController() && (status_.binding.conversation != "new" || pending_ == Pending::Creation)) {
                enable(status_.binding, labels_, instructions_);
            } else {
                changed();
            }
        }
    }

    bool Observations::specialized() const {
        return specialized_;
    }

    void Observations::enable(agent::ObservationBinding binding, agent::SourceLabels labels, std::string instructions) {
        if (status_.active()) {
            invalidate();
        }
        ++status_.generation;
        status_.ownerSuspended = false;
        status_.failure.clear();
        const bool creating = binding.conversation == "new";
        if (pending_ == Pending::Creation &&
            (!creating || binding.workspace != status_.binding.workspace || instructions != instructions_)) {
            pending_ = Pending::Request;
        }
        specialized_ = !creating && binding.conversation == status_.binding.conversation && specialized_;
        instructions_ = creating ? std::move(instructions) : "";
        labels_ = std::move(labels);
        generation_ = sdk_.providerGeneration();
        status_.binding = std::move(binding);
        status_.state = pending_ != Pending::None ? "draining" : "checking";
        status_.reason.clear();
        if (creating && status_.creationUnresolved) {
            invalidate("reconcile the thread ID before re-enabling");
        } else if (creating && !status_.binding.workspace.starts_with('/')) {
            invalidate("new conversation requires a separate absolute workspace");
        } else if (!status_.binding.valid() || !std::ranges::all_of(labels_ | std::views::values, valid)) {
            invalidate("invalid observation binding");
        } else if (!authorized()) {
            invalidate();
        } else if (pending_ == Pending::None) {
            begin();
        } else {
            changed();
        }
    }

    template <typename Operation, typename Callback>
    void Observations::request(Json params, Callback callback) {
        if (authorized() && pending_ == Pending::None) {
            pending_ = std::is_same_v<Operation, ThreadStart>
                           ? Pending::Creation
                           : (std::is_same_v<Operation, TurnStart> || std::is_same_v<Operation, ThreadInjectItems> ? Pending::Submission
                                                                                                                   : Pending::Request);
            try {
                using Disposition = CodexBridge::Disposition;
                sdk_.requestTyped(
                    Operation::method,
                    std::make_optional(std::move(params)),
                    [this, epoch = status_.generation, callback = std::move(callback)](
                        Json message, Disposition disposition, SendResult result) {
                        constexpr bool creation = std::is_same_v<Operation, ThreadStart>;
                        constexpr bool submission = std::is_same_v<Operation, TurnStart> || std::is_same_v<Operation, ThreadInjectItems>;
                        const auto pending = std::exchange(pending_, Pending::None);
                        const bool lost = disposition == Disposition::Uncertain;
                        const bool confirmed = disposition == Disposition::Confirmed;
                        const bool current = epoch == status_.generation;
                        const auto weak = std::weak_ptr(lifetime_);
                        typename Operation::Response response(std::move(message));

                        // Settlement belongs to the operation, permission to act to the binding.
                        status_.uncertainOperations += lost;
                        status_.uncertain += submission && lost;
                        status_.discarded += submission && result == SendResult::Unavailable;
                        status_.refused += submission && (disposition == Disposition::Refused || result == SendResult::Refused);
                        status_.inserted += std::is_same_v<Operation, ThreadInjectItems> && confirmed;
                        if constexpr (creation) {
                            const auto id = confirmed ? response.thread().id().value_or("") : "";
                            const bool unknown = confirmed && (id.empty() || id == "new");
                            status_.uncertainOperations += unknown;
                            // A changed procedure cannot adopt a late ID, or authorize another
                            // creation while the first one is unaccounted for.
                            if (status_.binding.conversation == "new" && (lost || unknown)) {
                                status_.creationUnresolved = true;
                            } else if (pending == Pending::Creation && confirmed) {
                                status_.binding.conversation = id;
                                specialized_ = !instructions_.empty();
                                instructions_.clear();
                            }
                        }

                        if ((current || (creation && pending == Pending::Creation)) && !confirmed) {
                            invalidate(result == SendResult::Refused         ? "local transport refused request"
                                       : disposition == Disposition::Refused ? std::string(Operation::method) + " refused"
                                                                             : "");
                        } else if (creation && status_.binding.conversation == "new" && status_.creationUnresolved) {
                            invalidate();
                        } else if (status_.state == "draining" && authorized()) {
                            begin();
                        } else if constexpr (!submission) {
                            if (current && authorized()) {
                                try {
                                    callback(response.getPayload());
                                } catch (...) {
                                    if (epoch == status_.generation && authorized()) {
                                        invalidate("invalid observation response");
                                    }
                                }
                            }
                        }
                        if (!weak.expired()) {
                            changed();
                        }
                    },
                    true);
            } catch (...) {
                // A throwing sender has already disconnected and settled every pending operation.
                std::clog << "codex-frontend: observation send failed\n";
            }
        }
    }

    void Observations::notify() {
        if (const auto receiver = receiver_) {
            const auto snapshot = status_;
            try {
                (*receiver)(snapshot, nullptr);
            } catch (...) {
                std::clog << "codex-frontend: observation callback failed\n";
            }
        }
    }

    bool Observations::workspace(const Json& thread) {
        const auto epoch = status_.generation;
        const auto weak = std::weak_ptr(lifetime_);
        if (thread.contains("cwd") && (status_.state == "checking" || thread.at("cwd") != status_.binding.workspace)) {
            // The owner can reject a newly discovered workspace before resume or admission.
            status_.binding.workspace = thread.at("cwd").get<std::string>();
            notify();
        }

        return !weak.expired() && epoch == status_.generation && authorized();
    }

    void Observations::begin() {
        status_.state = "checking";
        changed();
        const auto& b = status_.binding;
        if (b.conversation == "new") {
            Json params{{"cwd", b.workspace}};
            if (!instructions_.empty()) {
                params["developerInstructions"] = instructions_;
            }
            if (workspace(params)) {
                request<ThreadStart>(std::move(params), [this](const Json& result) {
                    if (workspace(result.at("thread"))) {
                        ready();
                    }
                });
            }
        } else {
            request<ThreadRead>({{"threadId", b.conversation}}, [this, revision = activityRevision_](const Json& result) {
                const auto& thread = result.at("thread");
                const auto& type = thread.at("status").at("type");
                if (thread.at("id") != status_.binding.conversation || thread.value("archived", false) ||
                    (type != "notLoaded" && type != "idle" && type != "active")) {
                    invalidate("conversation unavailable");
                } else if (workspace(thread)) {
                    if (type == "notLoaded" && revision != activityRevision_) {
                        begin();
                    } else if (type == "notLoaded") {
                        request<ThreadResume>({{"threadId", status_.binding.conversation}}, [this, revision](const Json& resumed) {
                            const auto& loaded = resumed.at("thread");
                            const bool match = loaded.at("id") == status_.binding.conversation;
                            if (match && loaded.at("status").at("type") == "idle") {
                                if (workspace(loaded)) {
                                    ready();
                                }
                            } else if (match && revision != activityRevision_ && loaded.at("status").at("type") == "active") {
                                begin();
                            } else {
                                invalidate("conversation could not be resumed idle");
                            }
                        });
                    } else {
                        if (revision == activityRevision_) {
                            threadActive_ = type == "active";
                        }
                        ready();
                    }
                }
            });
        }
    }

    void Observations::ready() {
        status_.creationUnresolved = false;
        status_.state = "ready";
        status_.reason.clear();
        changed();
    }

    bool Observations::busy() const {
        const auto& binding = status_.binding;
        const auto turns = turns_.find(binding.conversation);
        const bool waiting = eventTurn_ && (binding.policy == "turn" || eventTurn_->first == binding.conversation);

        return binding.policy != "display" && (threadActive_ || waiting || (turns != turns_.end() && !turns->second.live.empty()) ||
                                               std::ranges::any_of(sdk_.pending_ | std::views::values, [&](const auto& request) {
                                                   return !request.retired && request.conversation == binding.conversation;
                                               }));
    }

    void Observations::drain() {
        timer_.cancel();
        authority();
        const auto now = now_();
        const auto& b = status_.binding;
        const auto age = milliseconds(b.maxAgeMs);
        const auto expired = [&](const Reservation& item) {
            return now >= item.offer.received + age;
        };
        status_.expired += std::erase_if(queue_, expired);
        if (slot_ && expired(*slot_)) {
            slot_.reset();
            ++status_.expired;
        }

        const bool blocked = busy();
        if (blocked && slot_) {
            if (queue_.size() < static_cast<std::size_t>(b.capacity)) {
                queue_.push_front(std::move(*slot_));
            } else {
                ++status_.displaced;
            }
            slot_.reset();
        }

        const bool available = authorized() && status_.state == "ready" && pending_ == Pending::None && !blocked;
        if (available && now >= next_ && !slot_ && !queue_.empty()) {
            slot_ = std::move(queue_.front());
            queue_.pop_front();
        }
        status_.queued = queue_.size();
        status_.inFlight = slot_ || pending_ == Pending::Submission;

        auto wake = Clock::time_point::max();
        if (!queue_.empty()) {
            const auto first = std::ranges::min_element(queue_, {}, [](const Reservation& r) {
                return r.offer.received;
            });
            wake = first->offer.received + age;
            if (available && now < next_) {
                wake = std::min(wake, next_);
            }
        }
        if (slot_) {
            wake = std::min(wake, slot_->offer.received + age);
        }
        if (wake != Clock::time_point::max()) {
            timer_ = core::timer::Timer::singleshotTimer(
                [this] {
                    changed();
                },
                std::max(0.000001, duration<double>(wake - now).count()));
        }

        if (slot_ && available && b.policy == "display") {
            const auto value = std::move(slot_->offer);
            const auto epoch = status_.generation;
            slot_.reset();
            next_ = now + milliseconds(b.intervalMs);
            const auto weak = std::weak_ptr(lifetime_);
            bool displayed = false;
            if (const auto receiver = receiver_) {
                const auto snapshot = status_;
                try {
                    (*receiver)(snapshot, &value);
                    displayed = true;
                } catch (...) {
                    std::clog << "codex-frontend: display callback failed\n";
                }
            }
            if (!weak.expired()) {
                status_.displayed += displayed;
                status_.discarded += !displayed;
                if (!displayed && status_.generation == epoch) {
                    status_.reason = "display unavailable";
                }
                changed();
            }
        } else {
            const auto weak = std::weak_ptr(lifetime_);
            if (slot_ && available) {
                request<ThreadRead>({{"threadId", b.conversation}}, [this, revision = activityRevision_](const Json& result) {
                    const auto& thread = result.at("thread");
                    const auto& type = thread.at("status").at("type");
                    const bool fresh = revision == activityRevision_;
                    if (thread.at("id") != status_.binding.conversation ||
                        (fresh && (thread.value("archived", false) || (type != "idle" && type != "active")))) {
                        invalidate("conversation unavailable");
                    } else {
                        if (fresh) {
                            threadActive_ = type == "active";
                        }
                        if (fresh && slot_ && !busy()) {
                            if (workspace(thread) && slot_ && revision == activityRevision_ && !busy()) {
                                dispatch();
                            }
                        } else {
                            changed();
                        }
                    }
                });
            }
            if (!weak.expired()) {
                notify();
            }
        }
    }

    void Observations::dispatch() {
        const auto& b = status_.binding;
        const auto item = std::move(*slot_);
        slot_.reset();
        const auto now = now_();
        if (now >= item.offer.received + milliseconds(b.maxAgeMs)) {
            ++status_.expired;
            changed();
        } else {
            next_ = now + milliseconds(b.intervalMs);
            Json output{{"namespace", item.label.nameSpace}, {"name", item.label.name}, {"output", item.offer.content}};
            if (b.policy == "context") {
                output["type"] = "function_call_output";
                request<ThreadInjectItems>({{"threadId", b.conversation}, {"items", Json::array({std::move(output)})}}, nullptr);
            } else {
                request<TurnStart>({{"threadId", b.conversation}, {"input", Json::array()}, {"toolOutput", std::move(output)}}, nullptr);
            }
        }
    }

    void Observations::disconnected() {
        turns_.clear();
        const bool unresolved = std::exchange(eventTurn_, std::nullopt).has_value();
        status_.unresolved += unresolved;
        if (status_.active()) {
            invalidate();
        } else if (unresolved) {
            changed();
        }
    }

    void Observations::submitted(
        const std::string& conversation, const Json& message, const Terminals* early, bool event, bool retired, bool staleOrLost) {
        const bool current = !retired && !staleOrLost && authorized() && conversation == status_.binding.conversation;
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
                    changed();
                }
            } else if (name.empty()) {
                status_.uncertainOperations += event;
                status_.uncertain += event;
                if (current) {
                    invalidate("turn identity unavailable");
                }
            } else {
                if (early->overflow && current) {
                    invalidate("turn ordering uncertain");
                }
                if (!retired) {
                    turns_[conversation].live.insert(name);
                }
                if (event) {
                    eventTurn_.emplace(conversation, name);
                }
            }
        } else if (current) {
            changed();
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
            ++status_.unresolved;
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
            if (thread == status_.binding.conversation && closed && generation_ == sdk_.providerGeneration()) {
                invalidate("conversation unavailable");
            } else if (thread == status_.binding.conversation && authorized()) {
                if (method == "turn/started" && !id.empty()) {
                    ++activityRevision_;
                    turns_[thread].live.insert(id);
                    changed();
                } else if (method == "thread/status/changed") {
                    const auto status = params->find("status");
                    const auto type = status != params->end() && status->is_object() ? status->value("type", Json()) : Json();
                    if (type == "active" || type == "idle") {
                        ++activityRevision_;
                        threadActive_ = type == "active";
                        changed();
                    } else {
                        invalidate("conversation unavailable");
                    }
                } else if (completed) {
                    ++activityRevision_;
                    threadActive_ = false;
                    changed();
                }
            }
            if (outcome) {
                changed();
            }
        }
    }
} // namespace ai::openai::codex::frontend
