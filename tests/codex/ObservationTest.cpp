/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "TestHarness.h"
#include "ai/openai/codex/frontend/AutonomousController.h"
#include "ai/openai/codex/protocol/Envelope.h"

#include <algorithm>
#include <core/SNodeC.h>
#include <random>

namespace {
    using namespace ai::agent;
    using namespace std::chrono_literals;
    namespace codex = ai::openai::codex;
    namespace protocol = codex::protocol;
    using codex::frontend::SendResult;
    using Json = nlohmann::json;

    ObservationClock::time_point instant{100s};
    ObservationClock::time_point clockNow() {
        return instant;
    }

    bool balanced(const ObservationStatus& s) {
        return s.offered == s.rejected + s.displaced + s.expired + s.discarded + s.displayed + s.inserted + s.started + s.refused +
                                s.uncertain + s.queued + s.inFlight &&
               s.started == s.completed + s.failed + s.interrupted + s.unresolved + s.running && s.inFlight <= 1 && s.running <= 1 &&
               s.queued <= static_cast<unsigned>(s.binding.capacity);
    }

    void tick() {
        for (int i = 0; i < 4; ++i) {
            core::SNodeC::tick();
        }
    }

    void authorize(codex::frontend::CodexBridge& sdk) {
        sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 1));
        sdk.receive(protocol::providerEvent("ready", 1, 2));
    }

    Observation sample(std::uint64_t id = 1) {
        return {id, 42, 123, instant, "{\"value\":42}"};
    }
    struct Peer {
        std::vector<Json> requests;
        bool writable = true;
        codex::frontend::CodexBridge sdk{[this](const Json& frame) {
                                             if (writable && frame.at("kind") == "appserver") {
                                                 requests.push_back(frame.at("payload"));
                                             }

                                             return writable ? SendResult::Accepted : SendResult::Refused;
                                         },
                                         clockNow};
        codex::frontend::Observations& events = sdk.observations();
        const ObservationStatus& status = events.status();
        ObservationBinding binding{.conversation = "alpha", .policy = "turn", .maxBytes = 65536, .intervalMs = 100};
        SourceLabels labels{{1, {"plant", "reading"}}};

        Peer() {
            instant += 2s;
            authorize(sdk);
        }

        void send(Json message) {
            sdk.receive({{"kind", "appserver"}, {"payload", std::move(message)}});
        }

        void result(Json data, Json id = nullptr) {
            send({{"id", id.is_null() ? requests.back().at("id") : id}, {"result", std::move(data)}});
        }

        void snapshot(std::string state = "idle", std::string conversation = "alpha", Json id = nullptr) {
            result({{"thread", {{"id", conversation}, {"status", {{"type", state}}}}}}, id);
        }

        void notify(std::string method, std::string id = "", std::string thread = "alpha", std::string outcome = "failed") {
            send({{"method", method},
                  {"params", {{"threadId", thread}, {"turn", {{"id", id}, {"status", outcome}}}, {"status", {{"type", outcome}}}}}});
        }

        void ack(std::string id, Json request = nullptr) {
            result({{"turn", {{"id", id}}}}, request);
        }

        void ready() {
            instant += 2s;
            events.enable(binding, labels);
            snapshot("idle", binding.conversation);
            tick();
        }

        void start() {
            ready();
            events.submit(sample());
            tick();
            snapshot("idle", binding.conversation);
        }
    };

    using Harness = tests::codex::TestHarness;

    void dispositions(Harness& test) {
        for (const std::string phase : {"read", "context", "turn", "new"}) {
            for (const std::string scenario : {"reply first",
                                               "loss first",
                                               "suspend before",
                                               "suspend after",
                                               "disabled",
                                               "unavailable",
                                               "refused",
                                               "provider",
                                               "controller first"}) {
                codex::frontend::AutonomousController owner;
                auto& sdk = owner.bridge();
                auto& events = sdk.observations();
                const auto& status = events.status();
                std::vector<Json> requests;
                const auto local = scenario == "unavailable" ? SendResult::Unavailable
                                   : scenario == "refused"   ? SendResult::Refused
                                                             : SendResult::Accepted;
                auto result = SendResult::Accepted;
                sdk.setSender([&](const Json& frame) {
                    if (frame.at("kind") == "appserver") {
                        requests.push_back(frame.at("payload"));
                    }

                    return result;
                });
                const bool create = phase == "new";
                const bool submit = phase == "turn" || phase == "context";
                owner.configure(
                    {.conversation = create ? "new" : "alpha", .policy = phase == "context" ? "context" : "turn", .workspace = "/project"},
                    "");
                events.addSource(1, {"room", "lamp"});
                const auto reply = [&](const Json& message) {
                    sdk.receive({{"kind", "appserver"}, {"payload", message}});
                };
                const auto idle = [&] {
                    reply({{"id", requests.back()["id"]}, {"result", {{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}}}});
                };
                result = submit ? SendResult::Accepted : local;
                authorize(sdk);
                if (submit) {
                    idle();
                    events.submit({1, 1, 0, ObservationClock::now(), "{}"});
                    tick();
                    result = local;
                    idle();
                }
                result = SendResult::Accepted;
                const auto id = requests.back()["id"];
                const auto count = requests.size();
                if (scenario == "suspend before") {
                    events.suspend();
                } else if (scenario == "disabled") {
                    events.disable();
                } else if (scenario == "controller first") {
                    sdk.receive(protocol::controllerEvent("other", 3));
                }
                if (scenario == "provider") {
                    reply(protocol::jsonRpcError(id, -32020, "provider refusal"));
                } else if (scenario == "reply first" || scenario == "controller first") {
                    reply(protocol::jsonRpcError(id, -32002, "provider unavailable"));
                }
                sdk.receive(protocol::providerEvent("disconnected", 1, 4));
                sdk.receive(protocol::providerEvent("disconnected", 1, 5));
                if (scenario == "suspend after") {
                    events.suspend();
                }
                reply(protocol::jsonRpcError(id, -32002, "late"));
                sdk.receive(protocol::providerEvent("ready", 2, 6));
                if (scenario == "controller first") {
                    test.expect(requests.size() == count, "both authorities required");
                }
                sdk.receive(protocol::controllerEvent("me", 7));
                sdk.receive(protocol::providerEvent("disconnected", 1, 8));
                const bool permanent = scenario == "refused" || scenario == "provider";
                const bool uncertain = !permanent && scenario != "unavailable";
                const bool manual = scenario.starts_with("suspend");
                const bool recover = (!create || scenario == "unavailable") && !permanent && scenario != "disabled";
                const auto note = phase + " " + scenario;
                test.expect(requests.size() == count + (recover && !manual) && status.creationUnresolved == (create && uncertain), note);
                if (manual || scenario == "disabled") {
                    events.resume();
                }
                if (recover) {
                    test.expect(requests.size() == count + 1 && requests.back()["method"] == (create ? "thread/start" : "thread/read"),
                                note + " exact recovery");
                    reply({{"id", id}, {"result", {{"turn", {{"id", "stale"}}}}}});
                    idle();
                }
                test.expect(owner.ready() == recover && status.refused == (permanent && submit) &&
                                status.discarded == (scenario == "unavailable" && submit) && status.uncertainOperations == uncertain &&
                                status.uncertain == (uncertain && submit) && status.started == 0 && status.inserted == 0 &&
                                balanced(status),
                            note + " no replay");
                owner.stop();
                tick();
            }
        }
    }

    void outcomes(Harness& test) {
        for (const auto* close : {"thread/closed", "thread/archived"}) {
            for (const std::string order : {"ACT", "CAT", "CTA", "ATC", "TAC", "TCA"}) {
                Peer p;
                p.start();
                const auto request = p.requests.back()["id"];
                for (const char step : order) {
                    if (step == 'C') {
                        p.notify(close);
                    } else if (step == 'A') {
                        p.ack("id", request);
                    } else {
                        p.notify("turn/completed", "id");
                    }
                }
                p.ack("id", request);
                p.notify("turn/completed", "id", "alpha", "completed");
                test.expect(!p.status.active() && p.status.failed == 1 && !p.status.unresolved && balanced(p.status), order + close);
            }
        }
        Peer p;
        p.start();
        p.ack("shared");
        p.events.suspend();
        p.notify("turn/completed", "shared", "beta");
        p.binding.conversation = "beta";
        p.binding.policy = "context";
        p.start();
        test.expect(p.requests.back()["method"] == "thread/inject_items" && p.status.running, "foreign turn permits context on beta");
        p.result(Json::object());
        p.notify("turn/completed", "shared");
        p.binding.policy = "turn";
        p.start();
        p.ack("shared");
        p.notify("turn/completed", "shared", "alpha");
        test.expect(p.status.running && p.status.failed == 1, "same ID in a second conversation");
        p.sdk.receive(protocol::providerEvent("ready", 2, 15));
        p.start();
        p.ack("shared");
        p.sdk.receive(protocol::providerEvent("disconnected", 1, 16));
        p.sdk.receive(protocol::appServerEnvelope(
            "me",
            protocol::Role::Controller,
            14,
            {{"method", "turn/completed"}, {"params", {{"threadId", "beta"}, {"turn", {{"id", "shared"}, {"status", "failed"}}}}}}));
        test.expect(p.status.running && p.status.failed == 1, "delayed terminal predates provider generation");
        p.notify("turn/completed", "shared", "beta", "interrupted");
        test.expect(p.status.interrupted == 1 && p.status.unresolved == 1 && balanced(p.status), "ID reuse after provider replacement");

        Peer missing;
        missing.start();
        missing.ack("");
        test.expect(!missing.status.active() && missing.status.uncertain == 1 && balanced(missing.status), "no invented start");
        Peer overflow;
        overflow.start();
        for (const auto* id : {"first", "second", "excess"}) {
            overflow.notify("turn/completed", id);
        }
        overflow.ack("unknown");
        test.expect(!overflow.status.active() && overflow.status.running, "overflow disarms without guessing outcome");
        overflow.notify("turn/completed", "unknown");
        test.expect(overflow.status.failed == 1 && balanced(overflow.status), "late matching terminal after overflow");
    }

    void creation(Harness& test) {
        for (const std::string outcome : {"uncertain", "unknown"}) {
            for (const std::string reconciliation : {"failed", "stale", "mismatched", "successful"}) {
                Peer p;
                const ObservationBinding create{.conversation = "new", .workspace = "/workspace"};
                p.events.enable(create, p.labels);
                p.events.enable(p.binding, p.labels);
                if (outcome == "uncertain") {
                    p.send(protocol::jsonRpcError(p.requests.front()["id"], -32002, "unavailable"));
                } else {
                    p.snapshot("idle", "");
                }

                const auto note = outcome + " creation after rebind, " + reconciliation + " reconciliation";
                test.expect(p.status.creationUnresolved && p.requests.back()["method"] == "thread/read", note);
                if (reconciliation == "stale") {
                    p.events.enable(create, p.labels);
                    p.snapshot();
                } else if (reconciliation == "failed") {
                    p.send(protocol::jsonRpcError(p.requests.back()["id"], -1, "denied"));
                } else {
                    p.snapshot("idle", reconciliation == "mismatched" ? "other" : "alpha");
                }

                const bool resolved = reconciliation == "successful";
                test.expect(p.status.creationUnresolved != resolved, note + " settlement");
                p.events.enable(create, p.labels);
                test.expect(std::ranges::count_if(p.requests,
                                                  [](const auto& request) {
                                                      return request.at("method") == "thread/start";
                                                  }) == 1 + resolved &&
                                (resolved || p.status.failure == "reconcile the thread ID before re-enabling"),
                            note + " retry");
            }
        }

        for (const std::string change : {"same", "workspace", "procedure", "suspend", "resume", "disable", "revoked"}) {
            Peer p;
            p.binding.conversation = "new";
            p.binding.workspace = "/workspace";
            p.events.enable(p.binding, p.labels, "procedure");
            const auto request = p.requests.back()["id"];
            if (change == "suspend" || change == "resume") {
                p.events.suspend();
                if (change == "resume") {
                    p.events.resume();
                    p.events.suspend();
                    p.events.resume();
                }
            } else if (change == "disable") {
                p.events.disable();
            } else if (change == "revoked") {
                p.sdk.receive(protocol::controllerEvent("other", 4));
            } else {
                if (change == "workspace") {
                    p.binding.workspace = "/other";
                }
                p.events.enable(p.binding, p.labels, change == "procedure" ? "changed" : "procedure");
            }
            p.snapshot("idle", "created", request);
            if (change == "workspace" || change == "procedure") {
                test.expect(p.requests.size() == 2 && !p.events.specialized() && p.requests.back()["method"] == "thread/start" &&
                                p.requests.back()["params"]["cwd"] == p.binding.workspace &&
                                p.requests.back()["params"]["developerInstructions"] == (change == "procedure" ? "changed" : "procedure"),
                            "new identity " + change);
            } else {
                test.expect(p.status.binding.conversation == "created" && p.events.specialized(), "late identity " + change);
                if (change == "suspend") {
                    p.events.resume();
                }
                if (p.status.active()) {
                    test.expect(p.requests.size() == 2 && p.requests.back()["params"] == Json{{"threadId", "created"}},
                                "check confirmed ID " + change);
                } else {
                    test.expect(p.requests.size() == 1, "no grant after " + change);
                }
            }
        }
        for (const std::string condition : {"success", "mismatch", "refusal", "lost", "revoked", "malformed", "replacement"}) {
            Peer p;
            p.binding.conversation = "new";
            p.binding.workspace = "/project";
            p.events.enable(p.binding, p.labels, "first");
            p.sdk.transportDisconnected("lost");
            authorize(p.sdk);
            p.events.enable(p.binding, p.labels, "second");
            test.expect(p.requests.size() == 1 && p.status.creationUnresolved, "never repeat unknown creation");
            p.binding.conversation = "alpha";
            p.events.enable(p.binding, p.labels);
            p.snapshot("notLoaded");
            test.expect(p.requests.back()["method"] == "thread/resume" && p.requests.back()["params"] == Json{{"threadId", "alpha"}},
                        "cold resume");
            if (condition == "refusal") {
                p.send(protocol::jsonRpcError(p.requests.back()["id"], -5, "denied"));
            } else if (condition == "lost") {
                p.sdk.transportDisconnected("lost");
            } else if (condition == "malformed") {
                p.result(Json::object());
            } else {
                if (condition == "revoked") {
                    p.sdk.receive(protocol::controllerEvent("other", 4));
                } else if (condition == "replacement") {
                    p.binding.conversation = "beta";
                    p.events.enable(p.binding, p.labels);
                }
                p.snapshot("idle", condition == "mismatch" ? "beta" : "alpha");
            }
            test.expect(p.status.creationUnresolved == (condition != "success") && !p.events.specialized(),
                        "exact authorized recovery " + condition);
        }

        for (const std::string scenario : {"empty",
                                           "no authority",
                                           "refused",
                                           "mismatch",
                                           "malformed",
                                           "revoked",
                                           "replaced",
                                           "new during read",
                                           "cold new",
                                           "active",
                                           "idle"}) {
            Peer p;
            p.binding.conversation = "new";
            p.binding.workspace = "/project";
            p.events.enable(p.binding, p.labels, "procedure");
            p.sdk.receive(protocol::providerEvent("ready", 2, 4));
            if (scenario == "no authority") {
                p.sdk.receive(protocol::controllerEvent("other", 5));
            }
            p.binding.conversation = scenario == "empty" ? "" : "alpha";
            p.events.enable(p.binding, p.labels);
            if (scenario == "empty" || scenario == "no authority") {
                test.expect(!p.status.active() && p.requests.size() == 1, "no recovery without ID and authority");
            } else {
                const auto request = p.requests.back()["id"];
                test.expect(p.requests.back()["params"] == Json{{"threadId", "alpha"}}, "reconcile only the selected ID");
                if (scenario == "refused") {
                    p.send(protocol::jsonRpcError(request, -32602, "no thread"));
                } else if (scenario == "malformed") {
                    p.result(Json::object());
                } else if (scenario == "revoked") {
                    p.sdk.receive(protocol::controllerEvent("other", 5));
                    p.snapshot();
                } else if (scenario == "replaced") {
                    p.binding.conversation = "beta";
                    p.events.enable(p.binding, p.labels);
                    p.snapshot("idle", "alpha", request);
                    test.expect(p.requests.back()["params"] == Json{{"threadId", "beta"}}, "drain the superseded recovery");
                } else if (scenario == "new during read" || scenario == "cold new") {
                    if (scenario == "cold new") {
                        p.snapshot("notLoaded");
                    }
                    p.binding.conversation = "new";
                    p.events.enable(p.binding, p.labels, "second");
                    p.snapshot();
                } else {
                    p.snapshot(scenario == "active" ? "active" : "idle", scenario == "mismatch" ? "other" : "alpha");
                }
            }
            const bool confirmed = scenario == "idle" || scenario == "active";
            test.expect(p.status.creationUnresolved != confirmed && !p.events.specialized() && (p.status.state == "ready") == confirmed &&
                            std::ranges::count_if(p.requests,
                                                  [](const auto& request) {
                                                      return request.at("method") == "thread/start";
                                                  }) == 1,
                        "creation after " + scenario);
        }

        for (const auto* variant : {"same", "workspace", "procedure"}) {
            Peer p;
            p.binding.conversation = "new";
            p.binding.workspace = "/project";
            p.events.enable(p.binding, p.labels, "procedure");
            if (std::string_view(variant) == "workspace") {
                p.binding.workspace = "/replacement";
            }
            p.events.enable(p.binding, p.labels, std::string_view(variant) == "procedure" ? "changed" : "procedure");
            p.send(protocol::jsonRpcError(p.requests.front()["id"], -32002, "provider disconnected"));
            test.expect(p.status.creationUnresolved && !p.status.active() && p.requests.size() == 1,
                        std::string("unknown creation blocks queued new ") + variant);
        }
    }

    void snapshots(Harness& test) {
        for (bool initial : {true, false}) {
            for (const std::string race : {"idle", "notLoaded", "wrong", "closed", "active"}) {
                Peer p;
                if (initial) {
                    p.events.enable(p.binding, p.labels);
                } else {
                    p.ready();
                    p.events.submit(sample());
                    tick();
                }
                auto request = p.requests.back()["id"];
                if (race == "closed") {
                    p.notify("thread/closed");
                } else if (race == "active") {
                    p.notify("thread/status/changed", "", "alpha", "idle");
                } else if (race != "wrong") {
                    p.notify("turn/started", "newer");
                }
                p.snapshot(race == "notLoaded" ? "notLoaded"
                           : race == "active"  ? "active"
                                               : "idle",
                           race == "wrong" ? "beta" : "alpha",
                           request);
                p.snapshot("idle", "alpha", request);
                tick();
                if (race == "closed" || race == "wrong") {
                    test.expect(!p.status.active() && balanced(p.status), "mismatched or retired snapshot");
                } else {
                    test.expect(p.requests.back()["method"] == "thread/read" && !p.status.started, "stale reply cannot resume or dispatch");
                    if (initial && race == "notLoaded") {
                        p.snapshot("active");
                    }
                    if (initial) {
                        p.events.submit(sample());
                    }
                    tick();
                    if (race != "active") {
                        test.expect(p.status.queued == 1, "new activity holds reservation");
                        p.notify("turn/completed", "newer");
                        tick();
                    }
                    test.expect(p.requests.back()["method"] == "thread/read" && p.requests.back()["id"] != request, "fresh eligibility");
                }
            }
        }
    }

    void boundaries(Harness& test) {
        for (const std::string policy : {"turn", "context", "display"}) {
            for (const auto bytes : {8191U, 8192U, 8193U, 65535U, 65536U, 65537U}) {
                Peer p;
                p.binding.policy = policy;
                p.ready();
                auto value = sample();
                value.content = Json{{"x", std::string(bytes - 8, 'x')}}.dump();
                bool displayed = false;
                p.events.onChange([&](const auto&, const auto* item) {
                    displayed |= item && item->content == value.content;
                });
                const bool admitted = bytes <= (policy == "display" ? 65536U : 8192U);
                test.expect(value.content.size() == bytes && (p.events.submit(value) == Admission::Accepted) == admitted,
                            policy + std::to_string(bytes));
                tick();
                if (admitted && policy != "display") {
                    p.snapshot();
                    const auto& params = p.requests.back().at("params");
                    test.expect((policy == "turn" ? params.at("toolOutput") : params.at("items").at(0)).at("output") == value.content,
                                "full document");
                }
                test.expect(displayed == (admitted && policy == "display") && balanced(p.status), "display and accounting");
            }
        }
    }

    void authorization(Harness& test) {
        Peer p;
        int raw = 0;
        p.sdk.onRawJson([&](auto, const auto&) {
            ++raw;
        });
        p.ready();
        auto id = p.requests.back()["id"];
        test.expect(!p.sdk.sendRawJson({{"jsonrpc", "2.0"}, {"method", "thread/read"}, {"id", id}}), "private identity reserved");
        p.snapshot("idle", "alpha", id);
        test.expect(raw == 0, "late private response invisible");
        p.sdk.releaseController();
        p.sdk.receive({{"kind", "bridge.diagnostic"}, {"code", "controller-release-rejected"}});
        test.expect(p.status.active(), "denied release preserves grant");
        p.sdk.transferController("other");
        p.sdk.receive(protocol::controllerEvent("other", 4));
        test.expect(!p.status.active() && p.events.submit(sample()) == Admission::Rejected, "confirmed transfer retires grant");
        p.sdk.receive(protocol::controllerEvent("me", 5));
        p.ready();
        p.sdk.onRawJson([&](auto, const auto&) {
            p.sdk.receive(protocol::providerEvent("ready", 2, 6));
        });
        p.notify("turn/started", "raw");
        test.expect(!p.status.active() && p.sdk.providerGeneration() == 2, "provider replaced within raw callback");
        p.sdk.onRawJson({});
        p.binding.policy = "display";
        p.ready();
        int calls = 0;
        p.events.onChange([&](const auto& status, const auto* value) {
            if (value) {
                ++calls;
                p.events.onChange([&](const auto&, const auto* item) {
                    calls += item != nullptr;
                });
                p.events.suspend();
                p.events.resume();
                p.snapshot();
                p.events.disable();
                test.expect(status.state == "ready" && p.status.state == "disabled", "nested decisions preserve receiver snapshot");
            }
        });
        p.events.submit(sample());
        tick();
        p.ready();
        p.events.submit(sample());
        tick();
        test.expect(calls == 2 && p.status.displayed == 2 && balanced(p.status), "receiver replacement inside invocation");
        p.events.onChange([](const auto&, const auto*) {
            throw std::runtime_error("throwing status receiver");
        });
        p.events.removeSource(1);
        tick();
        p.events.onChange({});
        auto owner = std::make_unique<Peer>();
        owner->binding.policy = "display";
        owner->ready();
        owner->events.onChange([&](const auto&, const auto* item) {
            if (item) {
                owner.reset();
            }
        });
        owner->events.submit(sample());
        tick();
        test.expect(!owner, "receiver may destroy bridge");
    }

    void interrupts(Harness& test) {
        for (bool typed : {false, true}) {
            for (bool known : {false, true}) {
                for (const std::string action :
                     {"early", "late", "refusal", "suspend", "disable", "handover", "prebinding", "overlap", "closed", "archived"}) {
                    Peer p;
                    p.binding.policy = "context";
                    if (action != "prebinding") {
                        p.ready();
                    }
                    const auto interrupt = [&](const std::string& id) {
                        if (known) {
                            p.notify("turn/started", id);
                        }
                        Json params{{"threadId", "alpha"}, {"turnId", id}};
                        if (typed) {
                            p.sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(params), {});
                        } else {
                            p.sdk.sendRawJson({{"jsonrpc", "2.0"}, {"method", "turn/interrupt"}, {"params", params}, {"id", "stop-" + id}});
                        }

                        return p.requests.back()["id"];
                    };
                    const auto request = interrupt("target");
                    if (action == "overlap") {
                        p.result(Json::object(), interrupt("peer"));
                    } else if (action == "early") {
                        p.notify("turn/completed", "target");
                    } else if (action == "disable") {
                        p.events.disable();
                    } else if (action == "suspend") {
                        p.events.suspend();
                    } else if (action == "handover") {
                        p.sdk.receive(protocol::controllerEvent("other", 3));
                        p.sdk.receive(protocol::controllerEvent("me", 4));
                    } else if (action == "closed" || action == "archived") {
                        p.notify("thread/" + action);
                    }
                    const bool retired = action == "closed" || action == "archived";
                    if (!p.status.active()) {
                        p.ready();
                    }
                    if (action == "refusal") {
                        p.send(protocol::jsonRpcError(request, -123, "denied"));
                        test.expect(!p.status.active(), "refusal requires reconciliation");
                        p.ready();
                    } else {
                        p.result(Json::object(), request);
                    }
                    const auto count = p.requests.size();
                    p.notify("turn/completed", "target", "beta");
                    p.events.submit(sample());
                    tick();
                    if (!retired && action != "early" && (known || action != "refusal")) {
                        test.expect(p.requests.size() == count && p.status.queued == 1, "hold until specific terminal " + action);
                        p.notify("turn/completed", "target");
                        tick();
                    }
                    if (action == "overlap") {
                        test.expect(p.requests.size() == count, "second interrupt remains");
                        p.notify("turn/completed", "peer");
                        tick();
                    }
                    test.expect(p.requests.size() == count + 1 && p.requests.back()["method"] == "thread/read" && balanced(p.status),
                                "release " + action);
                }
            }
        }
        Peer p;
        p.ready();
        p.sdk.setSender([&](const Json& frame) {
            p.events.disable();
            p.result(Json::object(), frame.at("payload").at("id"));

            return SendResult::Accepted;
        });
        p.sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(Json{{"threadId", "alpha"}, {"turnId", "unseen"}}), {});
        test.expect(!p.status.active(), "inline retirement during interrupt handoff");
        p.sdk.setSender([&](const Json& frame) {
            p.requests.push_back(frame.at("payload"));

            return SendResult::Accepted;
        });
        p.ready();
        p.events.submit(sample());
        tick();
        test.expect(p.requests.back()["method"] == "thread/read" && !p.status.queued, "inline retirement cleared the unseen hold");
        const auto before = p.requests.size();
        p.snapshot();
        test.expect(p.requests.size() == before + 1 && p.requests.back()["method"] == "turn/start", "fresh grant dispatch");
        p.events.enable(p.binding, p.labels);
        p.ack("");
        p.snapshot();
        test.expect(p.status.state == "ready" && p.status.uncertain == 1, "late missing identity cannot suspend replacement");
    }
} // namespace

int main(int argc, char** argv) {
    core::SNodeC::init(argc, argv);
    tests::codex::TestHarness test;
    dispositions(test);
    outcomes(test);
    creation(test);
    snapshots(test);
    boundaries(test);
    authorization(test);
    interrupts(test);
    tick();

    std::vector<Json> requests;
    bool writable = true;
    bool submitting = false;
    bool synchronous = false;
    const auto send = [&](const Json& envelope) {
        synchronous |= submitting;
        if (writable && envelope.at("kind") == "appserver") {
            requests.push_back(envelope.at("payload"));
        }

        return writable ? SendResult::Accepted : SendResult::Refused;
    };
    codex::frontend::CodexBridge sdk(send, clockNow);
    auto& events = sdk.observations();
    const auto& s = events.status();
    const auto reply = [&](Json payload) {
        payload["id"] = requests.back().at("id");
        sdk.receive({{"kind", "appserver"}, {"payload", payload}});
    };
    const auto thread = [&](const std::string& state = "idle") {
        reply({{"result", {{"thread", {{"id", "alpha"}, {"status", {{"type", state}}}}}}}});
    };
    const auto notify = [&](const std::string& method, const std::string& id) {
        sdk.receive(
            {{"kind", "appserver"},
             {"payload", {{"method", method}, {"params", {{"threadId", "alpha"}, {"turn", {{"id", id}, {"status", "completed"}}}}}}}});
    };
    ObservationBinding binding{.conversation = "alpha", .policy = "turn", .maxAgeMs = 1000, .intervalMs = 100};
    const SourceLabels labels{{1, {"plant", "lamp"}}, {2, {"plant", "pump"}}};
    const auto enable = [&] {
        instant += 2s;
        events.enable(binding, labels);
        thread();
        tick();
    };
    events.enable(binding, labels);
    test.expect(requests.empty() && events.submit(sample()) == Admission::Rejected, "inactive binding cannot admit");
    authorize(sdk);
    enable();
    test.expect(s.state == "ready" && requests.size() == 1, "one thread check without discovery");
    events.onChange([&](const auto&, const auto*) {
        synchronous |= submitting;
    });
    submitting = true;
    const auto first = events.submit(sample());
    const auto pending = events.submit(sample());
    const auto replaced = events.submit(sample(2));
    submitting = false;
    test.expect(first == Admission::Accepted && pending == Admission::Accepted && replaced == Admission::Replaced && !synchronous &&
                    requests.size() == 1 && s.queued == 1 && s.inFlight == 1 && balanced(s),
                "reserve one, replace pending only, defer callbacks");
    tick();
    test.expect(requests.size() == 2 && requests.back()["method"] == "thread/read", "coalesced fresh read");
    thread();
    const auto output = requests.back()["params"]["toolOutput"];
    test.expect(requests.back()["method"] == "turn/start" && requests.back()["params"]["input"] == Json::array() &&
                    output == Json{{"namespace", "plant"}, {"name", "lamp"}, {"output", sample().content}},
                "labelled external document without call ID");
    events.removeSource(1);
    test.expect(s.inFlight == 1 && s.queued == 1, "removal after handoff leaves submission and other source intact");
    notify("turn/completed", "early");
    reply({{"result", {{"turn", {{"id", "early"}}}}}});
    test.expect(s.completed == 1 && s.started == 1 && balanced(s), "early completion correlates once");
    instant += 99ms;
    events.removeSource(3);
    tick();
    test.expect(requests.size() == 3, "spacing applies from submission");
    instant += 1ms;
    events.removeSource(3);
    tick();
    thread();
    test.expect(requests.back()["params"]["toolOutput"]["name"] == "pump", "other pending source retained");
    reply({{"result", {{"turn", {{"id", "live"}}}}}});
    test.expect(s.running == 1 && s.inFlight == 0, "running turn no longer occupies submission slot");
    events.disable();
    test.expect(s.running == 1, "disable leaves confirmed turn running");
    sdk.transportDisconnected("lost");
    test.expect(s.unresolved == 1 && s.uncertain == 0 && balanced(s), "confirmed turn lost exactly once");

    authorize(sdk);
    binding.policy = "context";
    enable();
    auto offer = sample();
    offer.receivedMs = -999999;
    events.submit(offer);
    tick();
    instant += 1000ms;
    thread();
    test.expect(s.expired == 1 && !s.inFlight && requests.back()["method"] == "thread/read", "delayed read expires at monotonic boundary");
    offer.receivedMs = INT64_MAX;
    offer.received = instant;
    events.submit(offer);
    tick();
    thread();
    test.expect(requests.back()["params"]["items"][0]["type"] == "function_call_output", "wall jumps cannot change eligibility");
    events.disable();
    reply({{"result", Json::object()}});
    test.expect(s.inserted == 1 && !s.active() && balanced(s), "late context response settles without rearming");
    enable();
    events.submit(sample());
    tick();
    thread();
    sdk.receive(protocol::providerEvent("ready", 2, 3));
    test.expect(s.uncertain == 1 && s.unresolved == 1 && balanced(s), "provider replacement during submission never replays");
    enable();
    events.submit(sample());
    tick();
    writable = false;
    thread();
    writable = true;
    test.expect(s.refused == 1 && balanced(s), "immediate send refusal is definite");
    enable();
    const auto previous = s.discarded;
    events.submit(sample());
    tick();
    reply({{"error", {{"code", -123}, {"message", "read failed"}}}});
    test.expect(s.discarded == previous + 1 && s.refused == 1 && balanced(s), "preparation failure is a discard");

    enable();
    events.submit(sample());
    tick();
    events.removeSource(1);
    events.addSource(1, {"renamed", "light"});
    const auto count = requests.size();
    thread();
    tick();
    test.expect(requests.size() == count && !s.inFlight && balanced(s), "relabel cannot resurrect revoked slot");
    notify("turn/started", "other");
    events.submit(sample());
    tick();
    test.expect(s.queued == 1 && !s.inFlight, "busy conversation uses queue");
    notify("turn/completed", "other");
    tick();
    notify("turn/started", "race");
    thread();
    tick();
    test.expect(s.queued == 1 && requests.back()["method"] == "thread/read", "new activity invalidates idle read");
    notify("turn/completed", "race");
    tick();
    events.disable();
    events.enable(binding, labels);
    thread();
    thread();
    test.expect(s.state == "ready" && !s.inFlight && balanced(s), "retired read drains before replacement");

    for (bool typed : {false, true}) {
        for (bool early : {false, true}) {
            enable();
            const auto target = "cancel-" + std::to_string(requests.size());
            const Json params{{"threadId", "alpha"}, {"turnId", target}};
            if (typed) {
                sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(params), {});
            } else {
                sdk.sendRawJson({{"id", "interrupt"}, {"jsonrpc", "2.0"}, {"method", "turn/interrupt"}, {"params", params}});
            }
            const auto beforeInterrupt = requests.size();
            events.submit(sample());
            tick();
            test.expect(requests.size() == beforeInterrupt && s.queued == 1, "pending interrupt delays a fresh read");
            if (early) {
                notify("turn/completed", target);
            }
            reply({{"result", Json::object()}});
            tick();
            if (!early) {
                test.expect(requests.size() == beforeInterrupt && s.queued == 1, "interrupt acknowledgement is not a terminal event");
                notify("turn/completed", target);
                tick();
            }
            test.expect(requests.size() == beforeInterrupt + 1 && requests.back()["method"] == "thread/read",
                        "early or late terminal releases exactly one fresh read");
            thread();
            reply({{"result", Json::object()}});
            test.expect(!s.inFlight && !s.queued && balanced(s), "interrupt preserves and releases one observation");
        }
    }

    enable();
    sdk.sendRawJson(
        {{"id", "parallel"}, {"jsonrpc", "2.0"}, {"method", "turn/start"}, {"params", {{"threadId", "beta"}, {"input", Json::array()}}}});
    events.submit(sample());
    tick();
    test.expect(requests.back()["method"] == "thread/read" && s.inFlight, "another conversation does not block dispatch");
    thread();
    reply({{"result", Json::object()}});
    sdk.receive({{"kind", "appserver"}, {"payload", {{"id", "parallel"}, {"result", {{"turn", {{"id", "beta-turn"}}}}}}}});
    test.expect(balanced(s), "ordinary turn on another conversation stays out of observation accounting");

    binding.policy = "display";
    enable();
    events.onChange([&](const auto&, const auto* value) {
        if (value) {
            events.disable();
            throw std::runtime_error("receiver");
        }
    });
    const auto before = s.discarded;
    events.submit(sample());
    tick();
    test.expect(s.discarded == before + 1 && balanced(s), "reentrant failing receiver discards once");
    enable();
    events.onChange({});
    events.submit(sample());
    tick();
    test.expect(s.discarded == before + 2 && balanced(s), "missing display receiver settles");
    std::uint64_t delivered = 0;
    events.onChange([&](const auto&, const auto* value) {
        if (value) {
            ++delivered;
        }
    });

    std::mt19937 random(17);
    for (const int capacity : {0, 1, 4}) {
        binding.capacity = capacity;
        enable();
        bool correct = true;
        for (int i = 0; i < 30000; ++i) {
            const auto op = random() % 16;
            if (op < 9) {
                auto value = sample(random() % 3);
                value.receivedMs = op % 2 ? INT64_MAX : INT64_MIN;
                value.received -= std::chrono::milliseconds(random() % 1300);
                events.submit(std::move(value));
            } else if (op == 9) {
                events.removeSource(1);
            } else if (op == 10) {
                events.addSource(1, {"lamp", "value"});
            } else if (op == 11) {
                events.disable();
            } else if (op == 12) {
                events.enable(binding, labels);
                thread();
            } else {
                instant += std::chrono::milliseconds(random() % 1100);
                core::SNodeC::tick();
            }
            correct &= balanced(s) && delivered == s.displayed;
        }
        test.expect(correct && delivered > 0, "30000 randomized transitions balance and match real display calls");
    }
    events.disable();
    test.expect(!s.queued && !s.inFlight && balanced(s), "shutdown settles pending and reserved work");

    {
        codex::frontend::CodexBridge transient(send);
        authorize(transient);
        transient.observations().enable(binding, labels);
        transient.receive(
            {{"kind", "appserver"},
             {"payload", {{"id", requests.back()["id"]}, {"result", {{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}}}}}});
        transient.observations().submit({1, 1, 42, ObservationClock::now(), "{}"});
    }
    tick();
    binding.conversation = "new";
    binding.workspace = "/workspace";
    events.enable(binding, labels, "procedure");
    test.expect(requests.back()["params"]["developerInstructions"] == "procedure", "instructions only at creation");
    sdk.transportDisconnected("lost during creation");
    authorize(sdk);
    const auto creations = requests.size();
    events.enable(binding, labels, "procedure");
    test.expect(s.creationUnresolved && requests.size() == creations && s.uncertain == 1 && balanced(s),
                "uncertain creation requires reconciliation");
    tick();

    {
        codex::frontend::AutonomousController controller;
        auto& frontend = controller.bridge();
        frontend.setSender(send);
        binding.conversation = "alpha";
        controller.configure(binding, "");
        authorize(frontend);
        const auto calls = requests.size();
        frontend.receive(
            {{"kind", "appserver"}, {"payload", {{"id", requests.back()["id"]}, {"error", {{"code", -123}, {"message", "unavailable"}}}}}});
        frontend.receive(protocol::controllerEvent("me", 3));
        frontend.receive(protocol::providerEvent("ready", 1, 4));
        test.expect(!controller.ready() && requests.size() == calls && frontend.observations().status().state == "suspended",
                    "a permanent refusal survives repeated authority notifications");

        const Json request{{"kind", "appserver"}, {"payload", {{"method", "unknown/request"}, {"params", Json::object()}, {"id", 1}}}};
        writable = false;
        frontend.receive(request);
        writable = true;
        frontend.setSender([](const Json&) -> SendResult {
            throw std::runtime_error("transport lost");
        });
        frontend.receive(request);
        test.expect(controller.failedRefusals() == 2 && !frontend.connectionId(), "both rejected and throwing refusal sends are counted");
    }

    tick();

    // Exercise the same accounting across read, handoff and completion boundaries.
    binding.conversation = "alpha";
    binding.policy = "turn";
    bool correct = true;
    for (int index = 0; index < 1000; ++index) {
        binding.capacity = static_cast<int>(random() % 5);
        enable();
        const auto count = requests.size();
        events.submit(sample());
        tick();
        const auto op = random() % 8;
        if (op == 0) {
            events.removeSource(1);
        } else if (op == 1) {
            instant += 1s;
        } else if (op == 2) {
            events.disable();
        }
        if (op == 3) {
            reply({{"error", {{"code", -123}, {"message", "unavailable"}}}});
        } else {
            thread();
        }
        correct &= requests.size() == count + (op < 4 ? 1 : 2) && balanced(s);
        if (op >= 4) {
            const auto id = std::to_string(index);
            if (op == 4) {
                notify("turn/completed", id);
            } else if (op == 5) {
                events.suspend();
            }
            if (op == 6) {
                reply({{"error", {{"code", -123}, {"message", "denied"}}}});
            } else {
                reply({{"result", {{"turn", {{"id", id}}}}}});
                correct &= balanced(s);
                notify("turn/completed", id);
            }
        }
        correct &= !s.running && !s.inFlight && balanced(s);
    }
    test.expect(correct, "randomized revocation, expired and failed reads, early and late completions settle once");
    events.disable();
    tick();

    return test.result();
}
