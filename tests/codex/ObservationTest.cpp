/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/agent/Observation.h"

#include "TestHarness.h"
#include "ai/openai/codex/frontend/AutonomousController.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/Observations.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"

#include <chrono>
#include <core/SNodeC.h>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
    using namespace ai::agent;
    using namespace std::chrono_literals;
    namespace codex = ai::openai::codex;
    namespace protocol = codex::protocol;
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
} // namespace

int main(int argc, char** argv) {
    core::SNodeC::init(argc, argv);
    tests::codex::TestHarness test;
    std::vector<Json> requests;
    bool writable = true;
    bool submitting = false;
    bool synchronous = false;
    const auto send = [&](const Json& envelope) {
        synchronous |= submitting;
        if (writable && envelope.at("kind") == "appserver") {
            requests.push_back(envelope.at("payload"));
        }

        return writable;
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
        frontend.setSender([](const Json&) -> bool {
            throw std::runtime_error("transport lost");
        });
        frontend.receive(request);
        test.expect(controller.failedRefusals() == 2 && !frontend.connectionId(), "both rejected and throwing refusal sends are counted");
    }

    tick();

    for (const std::string method : {"thread/read", "turn/start", "thread/inject_items", "thread/start"}) {
        for (const bool responseFirst : {true, false}) {
            codex::frontend::AutonomousController controller;
            auto& frontend = controller.bridge();
            auto& observations = frontend.observations();
            const auto& status = observations.status();
            frontend.setSender(send);
            const bool creating = method == "thread/start";
            const bool submittingObservation = method == "turn/start" || method == "thread/inject_items";
            controller.configure({.conversation = creating ? "new" : "alpha",
                                  .policy = method == "turn/start" ? "turn" : "context",
                                  .workspace = "/workspace"},
                                 "");
            observations.addSource(1, {"plant", "lamp"});
            authorize(frontend);

            const auto idle = [&] {
                const Json result{{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}};
                frontend.receive({{"kind", "appserver"}, {"payload", {{"id", requests.back()["id"]}, {"result", result}}}});
            };
            if (submittingObservation) {
                idle();
                observations.submit({1, 1, 42, ObservationClock::now(), "{}"});
                tick();
                idle();
            }
            const auto scenario = method + (responseFirst ? " error before disconnect" : " disconnect before error");
            test.expect(requests.back()["method"] == method, scenario + " in flight");
            const auto sent = requests.size();
            const Json error{{"kind", "appserver"}, {"payload", protocol::jsonRpcError(requests.back()["id"], -32002, "lost")}};
            if (responseFirst) {
                frontend.receive(error);
                tick();
            }
            frontend.receive(protocol::providerEvent("disconnected", 1, 3));
            if (!responseFirst) {
                frontend.receive(error);
            }
            frontend.receive(protocol::providerEvent("ready", 2, 4));
            if (creating) {
                test.expect(status.creationUnresolved && !controller.ready() && requests.size() == sent, scenario + " never recreates");
            } else {
                test.expect(requests.size() == sent + 1 && requests.back()["method"] == "thread/read" &&
                                requests.back()["params"]["threadId"] == "alpha",
                            scenario + " checks the original conversation");
                idle();
                tick();
                test.expect(controller.ready() && requests.size() == sent + 1 && status.uncertain == submittingObservation &&
                                balanced(status),
                            scenario + " recovers without replay");
            }
        }
    }
    tick();

    for (const bool disable : {false, true}) {
        codex::frontend::AutonomousController controller;
        auto& frontend = controller.bridge();
        frontend.setSender(send);
        controller.configure({.conversation = "alpha"}, "");
        authorize(frontend);
        const auto sent = requests.size();
        frontend.transportDisconnected("lost");
        if (disable) {
            frontend.observations().disable();
        } else {
            frontend.observations().suspend();
        }
        authorize(frontend);
        test.expect(requests.size() == sent && frontend.observations().status().state == (disable ? "disabled" : "suspended"),
                    "an explicit stop during loss cancels automatic recovery");
    }
    tick();

    {
        codex::frontend::AutonomousController agent;
        auto& frontend = agent.bridge();
        std::vector<Json> sent;
        frontend.setSender([&](const Json& frame) {
            sent.push_back(frame);

            return true;
        });
        agent.configure({.conversation = "alpha", .policy = "turn"}, "");
        frontend.receive(protocol::connectionEvent("opened", "agent", protocol::Role::Observer, 1));
        frontend.receive(protocol::providerEvent("ready", 1, 2));
        Json owners{{"kind", "bridge.controller"}, {"controllerConnectionId", "human"}, {"autonomousConnectionIds", Json::array()}};
        frontend.receive(owners);
        test.expect(sent.size() == 1 && sent.front().at("action") == "claimAutonomous" && sent.front().at("threadId") == "alpha",
                    "claim the configured thread while a person controls the session");
        owners["autonomousConnectionIds"] = {"agent"};
        frontend.receive(owners);
        const Json idle{{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}};
        frontend.receive({{"kind", "appserver"}, {"payload", {{"id", sent.back().at("payload").at("id")}, {"result", idle}}}});
        const auto grant = frontend.observations().status().generation;
        owners["controllerConnectionId"] = nullptr;
        frontend.receive(owners);
        owners["controllerConnectionId"] = "another";
        frontend.receive(owners);
        test.expect(agent.ready() && !frontend.isController() && frontend.hasObservationControl() && sent.size() == 2 &&
                        frontend.observations().status().generation == grant,
                    "changing operators neither suspends nor replays observations");
        agent.stop();
        test.expect(sent.back().at("action") == "release", "stop releases the autonomous grant");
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
