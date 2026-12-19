/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "ai/agent/Observation.h"

#include "TestHarness.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/MqttSource.h"
#include "ai/openai/codex/frontend/Observations.h"
#include "ai/openai/codex/protocol/Envelope.h"
#include "ai/openai/codex/protocol/generated/ProtocolTypes.h"
#include "core/SNodeC.h"

#include <algorithm>
#include <chrono>
#include <core/timer/Timer.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

int main(int argc, char** argv) {
    namespace codex = ai::openai::codex;
    namespace protocol = codex::protocol;
    using Json = nlohmann::json;
    using namespace ai::agent;
    core::SNodeC::init(argc, argv);
    tests::codex::TestHarness test;
    std::vector<Json> requests;
    std::string presented;
    Observation displayed{};
    bool writable = true;
    const auto send = [&](const Json& envelope) {
        if (writable && envelope.at("kind") == "appserver") {
            requests.push_back(envelope.at("payload"));
        }
        return writable;
    };
    codex::frontend::CodexBridge sdk(send);
    sdk.onRawJson([&](auto, const Json& message) {
        presented += message.dump();
    });
    auto& events = sdk.observations();
    events.onChange([&](const auto&, const auto* observation) {
        if (observation) {
            displayed = *observation;
            presented += observation->content;
        }
    });
    ObservationBinding binding;
    binding.conversation = "alpha";
    codex::frontend::MqttSource source{"mqtt", "in"};
    const auto reply = [&](const Json& result) {
        const auto id = requests.back().at("id");
        sdk.receive({{"kind", "appserver"}, {"payload", {{"id", id}, {"result", result}}}});
    };
    const auto notification = [&](const std::string& method, Json params) {
        params["threadId"] = "alpha";
        sdk.receive({{"kind", "appserver"}, {"payload", {{"method", method}, {"params", params}}}});
    };
    const auto thread = [&](std::string status) {
        reply({{"thread", {{"id", "alpha"}, {"status", {{"type", status}}}}}});
    };
    const auto ready = [&] {
        thread("idle");
        reply({{"data", {{{"name", "mqtt"}, {"tools", {{"mqtt_wait", Json::object()}}}}}}});
        reply({{"structuredContent", {{"connected", true}, {"waits", 0}}}});
        reply({{"structuredContent", {{"subscriptions", {{{"filter", "in"}, {"desired", true}, {"state", "active"}}}}}}});
        test.expect(requests.back().at("params").value("tool", "") == "mqtt_wait", "one authorized consuming wait");
    };
    const auto message = [&](std::string payload, bool retained = false) {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        return Json{{"structuredContent",
                     {{"status", "message"},
                      {"message",
                       {{"id", 1},
                        {"topic", "in"},
                        {"receivedMs", now},
                        {"retained", retained},
                        {"qos", 0},
                        {"dup", false},
                        {"payload", payload},
                        {"bytes", payload.size()},
                        {"encoding", "utf8"}}}}}};
    };

    sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Observer, 1));
    sdk.receive(protocol::providerEvent("ready", 1, 2));
    test.expect(requests.empty() && events.status().state == "disabled", "disabled by default");
    events.enable(binding, source.reception());
    test.expect(requests.empty(), "observer cannot arm");
    sdk.receive(protocol::controllerEvent("me", 3));
    test.expect(requests.empty(), "authority alone never enables reception");
    for (const auto& invalid : {codex::frontend::MqttSource{"mqtt", "in/#"}, codex::frontend::MqttSource{"mqtt", "in", 1}}) {
        events.enable(binding, invalid.reception());
        test.expect(requests.empty() && events.status().state == "suspended", "invalid source cannot issue calls");
    }
    events.enable(binding, source.reception());
    ready();
    auto count = requests.size();
    sdk.receive(protocol::controllerEvent("other", 4));
    sdk.receive(protocol::controllerEvent("me", 5));
    reply(message("secret"));
    test.expect(requests.size() == count && events.status().stale == 1 && presented.find("secret") == std::string::npos,
                "revoked wait is counted but invisible even after reacquiring control");
    events.enable(binding, source.reception());
    ready();
    const auto oldId = requests.back().at("id");
    sdk.receive(protocol::providerEvent("ready", 2, 6));
    sdk.receive({{"kind", "appserver"}, {"payload", {{"id", oldId}, {"result", message("secret")}}}});
    test.expect(events.status().state == "suspended" && presented.find("secret") == std::string::npos,
                "provider replacement invalidates pending and late traffic");
    events.enable(binding, source.reception());
    ready();
    events.suspend();
    reply(message("secret"));
    events.resume();
    ready();
    reply(message("secret", true));
    test.expect(events.status().dropped > 0 && presented.find("secret") == std::string::npos, "retained data suppressed");
    events.disable();
    binding.maxBytes = 256;
    events.enable(binding, source.reception());
    ready();
    reply(message(std::string(500, 'x')));
    test.expect(events.status().accepted == 0, "oversize publication refused");
    events.disable();
    {
        const auto before = events.status().dropped;
        auto policy = binding;
        policy.policy = "context";
        events.onChange([&](const auto&, const auto* received) {
            if (received) {
                events.disable();
            }
        });
        events.enable(policy, source.reception());
        ready();
        reply(message("revoked"));
        test.expect(events.status().dropped == before + 1 && events.status().state == "disabled",
                    "an admitted context document withdrawn during presentation is dropped exactly once");
        events.onChange([&](const auto&, const auto* observation) {
            if (observation) {
                displayed = *observation;
                presented += observation->content;
            }
        });
    }
    binding.policy = "context";
    events.enable(binding, source.reception());
    ready();
    notification("turn/started", {{"turn", {{"id", "busy"}}}});
    count = requests.size();
    reply(message("accepted"));
    test.expect(events.status().deferred == 1 && requests.size() == count, "active turn holds a single observation");
    notification("thread/closed", {});
    test.expect(events.status().state == "suspended", "closed thread disarms pending disposition");
    events.enable(binding, source.reception());
    ready();
    reply(message("accepted"));
    thread("idle");
    test.expect(requests.back().at("method") == "thread/inject_items", "explicit context insertion without a turn");
    reply(Json::object());
    test.expect(events.status().inserted == 1, "context confirmed");
    events.disable();
    events.enable(binding, source.reception());
    ready();
    auto other = binding;
    other.conversation = "beta";
    count = requests.size();
    events.enable(other, source.reception());
    test.expect(events.status().state == "draining" && requests.size() == count, "rebinding never overlaps an admitted wait");
    reply(message("secret"));
    test.expect(requests.back().at("params").at("threadId") == "beta" && presented.find("secret") == std::string::npos,
                "drained result cannot supply new conversation content");
    thread("idle");
    test.expect(events.status().state == "suspended", "mismatched thread ID never falls back");
    events.enable(binding, source.reception());
    thread("notLoaded");
    test.expect(requests.back().at("method") == "thread/resume", "resume an unloaded thread by exact ID");
    ready();
    auto wrong = message("secret");
    wrong["structuredContent"]["message"]["topic"] = "output";
    reply(wrong);
    test.expect(presented.find("secret") == std::string::npos, "response topic cannot expand the grant");
    events.enable(binding, source.reception());
    ready();
    auto expired = message("secret");
    expired["structuredContent"]["message"]["receivedMs"] = 1;
    reply(expired);
    test.expect(presented.find("secret") == std::string::npos, "expired data cannot reach presentation");
    events.enable(binding, source.reception());
    ready();
    sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams({{"threadId", "alpha"}, {"turnId", "busy"}}), {});
    const auto cancel = requests.back();
    requests.pop_back();
    reply(message("defer"));
    test.expect(events.status().reason == "cancelling", "interrupt holds external context");
    requests.push_back(cancel);
    reply(Json::object());
    count = requests.size();
    notification("turn/completed", {{"turn", {{"id", "busy"}, {"status", "interrupted"}}}});
    test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read", "recheck after terminal reconciliation");
    thread("idle");
    reply(Json::object());
    test.expect(events.status().inserted == 2, "one authorized insertion after cancellation");
    events.enable(binding, source.reception());
    ready();
    reply({{"structuredContent", {{"status", "timeout"}}}});
    reply({{"structuredContent", {{"connected", true}, {"waits", 0}}}});
    reply({{"structuredContent", {{"subscriptions", Json::array()}}}});
    test.expect(events.status().reason == "subscription withdrawn", "timeout cannot reverse an explicit withdrawal");
    binding.policy = "turn";
    events.enable(binding, source.reception());
    ready();
    reply(message("authorized"));
    test.expect(requests.back().at("method") == "thread/read", "recheck before submitting");
    count = requests.size();
    events.disable();
    thread("idle");
    test.expect(requests.size() == count, "disable during reconciliation prevents turn submission");
    events.enable(binding, source.reception());
    ready();
    reply(message("authorized"));
    thread("idle");
    const auto& turn = requests.back().at("params");
    test.expect(turn.at("input").empty() && turn.at("toolOutput").at("name") == "mqtt_wait" &&
                    turn.at("toolOutput").at("namespace") == "mqtt",
                "turn submission has only named external content");
    reply({{"turn", {{"id", "event"}}}});
    count = requests.size();
    events.disable();
    test.expect(count == requests.size() && events.status().started == 1, "disabling cannot interrupt accepted inference");
    notification("turn/completed", {{"turn", {{"id", "event"}, {"status", "completed"}}}});
    test.expect(events.status().completed == 1 && events.status().state == "disabled", "completion after disable retains accounting only");
    binding.policy = "display";
    source.retained = true;
    events.enable(binding, source.reception());
    ready();
    reply(message("snapshot", true));
    test.expect(presented.find("snapshot") != std::string::npos, "explicit retained opt-in");
    source.retained = false;
    for (int i = 0; i < 2; ++i) {
        events.enable(binding, source.reception());
        ready();
        reply(message("repeat"));
    }
    test.expect(presented.find("repeat") != presented.rfind("repeat"), "repeated payloads are independent observations");
    test.expect(requests.back().at("params").at("tool") == "mqtt_wait", "display never starts a turn");
    events.disable();
    writable = false;
    events.enable(binding, source.reception());
    test.expect(events.status().state == "suspended", "local refusal cannot spin");
    writable = true;
    events.enable(binding, source.reception());
    ready();
    reply({{"isError", true}});
    test.expect(events.status().state == "suspended", "MCP error suspends");
    events.enable(binding, source.reception());
    ready();
    const auto uncertain = events.status().uncertain;
    sdk.transportDisconnected("test");
    test.expect(events.status().state == "suspended" && events.status().uncertain == uncertain + 1,
                "disconnect invalidates binding with unknown consumption");
    events.disable();
    sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 7));
    sdk.receive(protocol::providerEvent("ready", 3, 8));
    binding.policy = "context";
    // A different result envelope exercises the same lifecycle without MQTT grants or preparation.
    using Source = codex::frontend::McpSource;
    Source fixture;
    fixture.server = "fixture";
    fixture.operation = "next";
    fixture.arguments = {{"window", 1}};
    fixture.classify = [](const Json& result) noexcept {
        return Source::Result{result.contains("sample") ? &result.at("sample") : nullptr};
    };
    static_assert(!std::is_invocable_v<decltype(Source::decode), const Json&, Observation&>);
    std::size_t decoded = 0;
    fixture.decode = [&decoded](const Json& sample, std::string& id, std::int64_t& receivedMs) {
        ++decoded;
        id = sample.at("key");
        receivedMs = sample.at("time");
        return std::string{};
    };
    const auto sample = [&](const std::string& key) {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return Json{{"structuredContent",
                     {{"sample", {{"key", key}, {"time", std::chrono::duration_cast<std::chrono::milliseconds>(now).count()}}}}}};
    };
    const auto armFixture = [&] {
        events.enable(binding, fixture);
        thread("idle");
        reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
        const auto& params = requests.back().at("params");
        test.expect(params.at("server") == "fixture" && params.at("tool") == "next" && params.at("arguments") == fixture.arguments,
                    "source supplies reception contract");
    };
    armFixture();
    const auto received = sample("visible");
    reply(received);
    const auto& selected = received.at("structuredContent").at("sample");
    test.expect(displayed.source == "fixture" && displayed.id == "visible" && displayed.receivedMs == selected.at("time") &&
                    displayed.content == selected.dump(),
                "metadata decoding preserves the selected source and complete document through presentation");
    thread("idle");
    const auto& item = requests.back().at("params").at("items").at(0);
    test.expect(item.at("namespace") == "fixture" && item.at("name") == "next" &&
                    item.at("output") == received.at("structuredContent").at("sample").dump() && !item.contains("role") &&
                    !item.contains("call_id"),
                "a named external document preserves the actual source and operation");
    reply(Json::object());
    armFixture();
    const auto stale = events.status().stale;
    events.enable(binding, source.reception());
    test.expect(events.status().state == "draining", "rebinding never overlaps consuming operations");
    reply(sample("revoked"));
    test.expect(events.status().stale == stale + 1 && presented.find("revoked") == std::string::npos,
                "a late consume uses its original source classification and never reaches presentation");
    ready();
    events.disable();
    reply({{"structuredContent", {{"status", "timeout"}}}});
    test.expect(events.status().stale == stale + 1, "late timeout is not a stale consume");

    // The local display limit and the Codex history limit apply to different operations.
    binding.maxBytes = 65536;
    for (const std::string policy : {"context", "turn", "display"}) {
        binding.policy = policy;
        for (const auto size : {8192U, 8193U, 12001U, 65536U}) {
            armFixture();
            auto packet = sample("sized");
            auto& document = packet["structuredContent"]["sample"];
            document["text"] = "";
            document["text"] = std::string(size - document.dump().size(), 'x');
            const auto admitted = events.status().accepted;
            const auto before = requests.size();
            const auto calls = decoded;
            reply(packet);
            if (policy == "display" || size <= 8192) {
                test.expect(events.status().accepted == admitted + 1, "complete document admitted at applicable boundary");
                test.expect(decoded == calls + 1 && displayed.source == "fixture" && displayed.content == document.dump(),
                            "one metadata decode leaves every admitted byte intact");
            } else {
                test.expect(decoded == calls, "oversize documents never reach the metadata decoder");
                test.expect(events.status().accepted == admitted && requests.size() == before &&
                                events.status().reason == "Codex document limit",
                            "unqualified document never reaches presentation, reconciliation or submission");
            }
            if (requests.size() != before) {
                events.disable();
                thread("idle");
            }
        }
    }

    binding.policy = "turn";
    armFixture();
    auto reserved = requests.back();
    const auto consumed = events.status().accepted;
    const auto requestCount = requests.size();
    reserved["method"] = "turn/start";
    reserved["params"] = {{"threadId", "alpha"}, {"input", Json::array()}};
    test.expect(!sdk.sendRawJson(reserved) && requests.size() == requestCount, "raw requests cannot impersonate a consuming wait");
    reply(sample("accounted"));
    test.expect(events.status().accepted == consumed + 1, "attempted impersonation never retires the admitted wait");
    thread("idle");
    reply({{"turn", {{"id", "failed-event"}}}});
    notification("thread/status/changed", {{"status", {{"type", "systemError"}}}});
    test.expect(!events.status().active(), "provider error retires reception");
    notification("turn/completed", {{"turn", {{"id", "failed-event"}, {"status", "failed"}}}});
    test.expect(events.status().failed == 1 && events.status().interrupted == 0 && !events.status().active(),
                "failure after suspension is accounted without restoring permission");
    test.expect(!sdk.sendRawJson(reserved), "retired identities remain private");
    sdk.receive({{"kind", "appserver"}, {"payload", {{"id", reserved["id"]}, {"result", sample("retired-secret")}}}});
    test.expect(presented.find("retired-secret") == std::string::npos, "late raw replies remain invisible");
    sdk.receive({{"kind", "appserver"}, {"payload", {{"id", reserved["id"]}, {"orphan", "invalid-secret"}}}});
    test.expect(presented.find("invalid-secret") == std::string::npos, "malformed late replies cannot disclose data");
    const auto ordinary =
        Json{{"jsonrpc", "2.0"}, {"id", 41}, {"method", "turn/start"}, {"params", {{"threadId", "alpha"}, {"input", Json::array()}}}};
    const auto respond = [&](Json id, const Json& result) {
        sdk.receive({{"kind", "appserver"}, {"payload", {{"id", id}, {"result", result}}}});
    };
    {
        codex::frontend::CodexBridge other(send);
        other.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 1));
        other.receive(protocol::providerEvent("ready", 1, 2));
        other.onRawJson([&](auto direction, const Json& payload) {
            if (direction == protocol::AppServerDirection::FromAppServer && payload.at("id") == 41) {
                other.receive(protocol::providerEvent("ready", 2, 3));
            }
        });
        const auto answer = [&](const Json& result) {
            const Json id = requests.back().at("id");
            other.receive({{"kind", "appserver"}, {"payload", {{"id", id}, {"result", result}}}});
        };
        test.expect(other.sendRawJson(ordinary), "ordinary turn admitted before raw observer changes generation");
        answer({{"turn", {{"id", "obsolete"}}}});
        other.observations().enable(binding, fixture);
        answer({{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}});
        answer({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
        answer(sample("independent"));
        test.expect(requests.back().at("method") == "thread/read",
                    "a raw callback cannot restore live-turn evidence from the replaced provider");
    }
    events.enable(binding, fixture);
    const auto resolving = requests.back().at("id");
    test.expect(sdk.sendRawJson(ordinary) && !sdk.sendRawJson(ordinary), "one admission per ordinary raw ID");
    const auto typed = sdk.turnStart(codex::generated::v2::TurnStartParams(ordinary.at("params")), {});
    auto collision = ordinary;
    collision["id"] = typed;
    test.expect(!sdk.sendRawJson(collision), "raw request cannot displace typed correlation");
    respond(resolving, {{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}});
    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
    notification("turn/completed", {{"turn", {{"id", "previous"}, {"status", "completed"}}}});
    count = requests.size();
    reply(sample("pending-user"));
    test.expect(requests.size() == count && events.status().state == "deferred", "older idle read cannot retire ordinary submissions");
    respond(typed, {{"turn", {{"id", "first"}}}});
    notification("turn/completed", {{"turn", {{"id", "first"}, {"status", "completed"}}}});
    test.expect(requests.size() == count, "another admitted submission still holds disposition");
    respond(41, {{"turn", {{"id", "second"}}}});
    notification("turn/completed", {{"turn", {{"id", "first"}, {"status", "completed"}}}});
    test.expect(requests.size() == count, "unrelated terminal notification cannot clear the active turn");
    notification("turn/completed", {{"turn", {{"id", "second"}, {"status", "completed"}}}});
    test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read", "reconcile once after matching completion");
    events.disable();
    thread("idle");
    armFixture();
    reply(sample("pending-recheck"));
    const auto recheck = requests.back().at("id");
    test.expect(sdk.sendRawJson(ordinary), "retired ordinary ID can be reused");
    count = requests.size();
    notification("turn/completed", {{"turn", {{"id", "earlier"}, {"status", "interrupted"}}}});
    respond(recheck, {{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}});
    test.expect(requests.size() == count && events.status().state == "deferred", "fresh submission wins over in-flight idle response");
    events.disable();
    respond(41, {{"turn", {{"id", "later"}}}});

    armFixture();
    events.onChange([&](const auto& status, const auto*) {
        if (status.reason == "binding replaced") {
            events.disable();
        }
    });
    events.enable(other, fixture);
    test.expect(events.status().state == "disabled", "newer explicit disable wins inside replacement notification");
    events.disable();
    reply(sample("discard"));
    int calls = 0;
    events.onChange([&](const auto&, const auto*) {
        ++calls;
        events.onChange([&](const auto&, const auto*) {
            ++calls;
            events.onChange({});
            events.resume();
        });
        events.suspend();
    });
    count = requests.size();
    events.enable(binding, fixture);
    test.expect(calls == 2 && requests.size() == count + 1, "receiver replacement, suspension and nested resume issue a single read");
    thread("idle");
    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
    events.onChange([&](const auto&, const auto*) {
        throw std::runtime_error("presentation failed");
    });
    bool sent = false;
    try {
        sent = sdk.releaseController();
    } catch (...) {
    }
    test.expect(sent && events.status().active(), "admission does not confirm release");
    sdk.receive(protocol::diagnosticEvent("controller-release-rejected", "answer first", "me", 6, {}));
    test.expect(events.status().active() && sdk.isController(), "denial preserves the current grant");
    test.expect(sdk.transferController("other") && events.status().active(), "transfer also requires confirmation");
    sdk.receive(protocol::controllerEvent("other", 7));
    test.expect(!events.status().active() && !sdk.isController(), "presentation failure cannot suppress confirmed release");
    sdk.receive(protocol::controllerEvent("me", 8));
    test.expect(!events.status().active(), "reacquisition never rearms the retired grant");
    events.onChange({});
    reply(sample("release-late"));
    armFixture();
    bool detached = false;
    events.onChange([&](const auto&, const auto*) {
        detached = !sdk.connectionId() && !sdk.isController() && !sdk.providerReady() && sdk.providerGeneration() == 0;
        throw std::runtime_error("teardown presentation failed");
    });
    const auto lost = events.status().uncertain;
    try {
        sdk.transportDisconnected("test");
    } catch (...) {
    }
    test.expect(detached && events.status().uncertain == lost + 1, "release all transport facts before notifying and drain despite throws");
    events.onChange({});
    sdk.transportDisconnected("cleanup");
    sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 9));
    sdk.receive(protocol::providerEvent("ready", 4, 10));
    binding.policy = "context";
    binding.policy = "turn";
    armFixture();
    reply(sample("interrupted"));
    thread("idle");
    reply({{"turn", {{"id", "interrupt-me"}}}});
    events.suspend();
    notification("turn/completed", {{"turn", {{"id", "interrupt-me"}, {"status", "interrupted"}}}});
    test.expect(events.status().interrupted == 1 && events.status().failed == 1 && !events.status().active(),
                "interrupted outcome is distinct after suspension");
    armFixture();
    reply(sample("lost outcome"));
    thread("idle");
    reply({{"turn", {{"id", "unresolved"}}}});
    events.disable();
    const auto beforeLoss = events.status().uncertain;
    sdk.receive(protocol::providerEvent("ready", 5, 11));
    notification("turn/completed", {{"turn", {{"id", "unresolved"}, {"status", "completed"}}}});
    test.expect(events.status().uncertain == beforeLoss + 1 && events.status().completed == 1,
                "generation replacement retires unresolved outcome without accepting a later spurious terminal event");
    const auto starts = events.status().started;
    armFixture();
    reply(sample("revoked-after-submit"));
    thread("idle");
    events.disable();
    reply({{"turn", {{"id", "after-disable"}}}});
    notification("turn/completed", {{"turn", {{"id", "after-disable"}, {"status", "failed"}}}});
    test.expect(events.status().started == starts + 1 && events.status().failed == 2 && !events.status().active(),
                "late successful submission is accounted without restoring permission");
    auto creating = binding;
    creating.conversation = "new";
    creating.workspace = "/first";
    events.enable(creating, fixture);
    creating.workspace = "/second";
    events.enable(creating, fixture);
    reply({{"thread", {{"id", "original"}}}});
    test.expect(requests.back().at("method") == "thread/start" && requests.back().at("params").at("cwd") == "/second",
                "a retired creation cannot select the replacement binding's conversation");
    events.disable();
    reply({{"thread", {{"id", "separate"}}}});

    creating.workspace = "/shared";
    events.enable(creating, fixture, "procedure A");
    test.expect(requests.back().at("params") == Json{{"cwd", "/shared"}, {"developerInstructions", "procedure A"}} && !events.specialized(),
                "a requested procedure is not a confirmed specialization");
    events.enable(creating, fixture, "procedure B");
    reply({{"thread", {{"id", "retired"}}}});
    test.expect(requests.back().at("method") == "thread/start" &&
                    requests.back().at("params").at("developerInstructions") == "procedure B" &&
                    events.status().binding.conversation == "new" && !events.specialized(),
                "different procedures cannot share a pending thread in the same workspace");
    events.enable(creating, fixture, "procedure B");
    reply({{"thread", {{"id", "specialized"}}}});
    test.expect(requests.back().at("method") == "thread/read" && requests.back().at("params").at("threadId") == "specialized" &&
                    events.specialized(),
                "the matching late creation retains the confirmed ID and procedure");
    events.disable();
    reply({{"thread", {{"id", "specialized"}, {"status", {{"type", "idle"}}}}}});

    for (const std::string scenario : {"empty ID",
                                       "no grant",
                                       "refused read",
                                       "wrong ID",
                                       "malformed",
                                       "revoked",
                                       "replaced",
                                       "new during read",
                                       "lost read",
                                       "cold refusal",
                                       "cold mismatch",
                                       "cold new",
                                       "cold success",
                                       "active",
                                       "discovery failure",
                                       "during loss"}) {
        codex::frontend::CodexBridge recovering(send);
        auto& reception = recovering.observations();
        const auto& status = reception.status();
        const auto first = requests.size();
        const auto calls = [&](const std::string& method) {
            return std::count_if(requests.begin() + static_cast<std::ptrdiff_t>(first), requests.end(), [&](const Json& request) {
                return request.at("method") == method;
            });
        };
        const auto answer = [&](const Json& result) {
            const auto id = requests.back().at("id");
            recovering.receive({{"kind", "appserver"}, {"payload", {{"id", id}, {"result", result}}}});
        };
        const auto reject = [&] {
            const auto id = requests.back().at("id");
            recovering.receive({{"kind", "appserver"}, {"payload", protocol::jsonRpcError(id, -32602, "no such thread")}});
        };
        const auto idle = Json{{"thread", {{"id", "alpha"}, {"status", {{"type", "idle"}}}}}};
        recovering.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 1));
        recovering.receive(protocol::providerEvent("ready", 1, 2));
        reception.enable(creating, fixture, "procedure A");
        if (scenario == "during loss") {
            reception.onChange([&](const auto&, const auto*) {
                reception.onChange({});
                reception.enable(creating, fixture, "procedure B");
                test.expect(status.state == "draining", "a reentrant replacement waits for the admitted creation");
            });
        } else {
            recovering.receive(protocol::providerEvent("disconnected", 1, 3));
        }
        recovering.receive(protocol::providerEvent("ready", 2, 4));
        test.expect(calls("thread/start") == 1 && status.uncertain == 1 && !status.active() && !reception.specialized() &&
                        status.reason.find("unresolved") != std::string::npos,
                    scenario + ": lost creation counted once");
        if (scenario == "empty ID" || scenario == "no grant" || scenario == "during loss") {
            if (scenario == "no grant") {
                recovering.receive(protocol::controllerEvent("other", 5));
                reception.enable(binding, fixture);
                recovering.receive(protocol::controllerEvent("me", 6));
            } else if (scenario == "empty ID") {
                reception.enable({}, fixture);
            }
            test.expect(status.state == "suspended" && requests.size() == first + 1, scenario + ": recovery refused locally");
        } else {
            reception.enable({.conversation = "alpha"}, fixture, "must never be reapplied");
            test.expect(status.state == "checking" && status.reason.find("unresolved") != std::string::npos,
                        scenario + ": the selected ID is still unconfirmed");
            test.expect(requests.back().at("method") == "thread/read" && requests.back().at("params") == Json{{"threadId", "alpha"}},
                        scenario + ": read only the operator-selected ID");
            if (scenario.starts_with("cold")) {
                answer({{"thread", {{"id", "alpha"}, {"status", {{"type", "notLoaded"}}}}}});
                test.expect(requests.back().at("method") == "thread/resume" && requests.back().at("params") == Json{{"threadId", "alpha"}},
                            scenario + ": cold recovery requires exact resume without a procedure");
            }
            if (scenario == "refused read" || scenario == "cold refusal") {
                reject();
            } else if (scenario == "wrong ID" || scenario == "cold mismatch") {
                answer({{"thread", {{"id", "beta"}, {"status", {{"type", "idle"}}}}}});
            } else if (scenario == "malformed") {
                answer(Json::object());
            } else if (scenario == "lost read") {
                recovering.receive(protocol::providerEvent("ready", 3, 5));
            } else if (scenario == "revoked") {
                recovering.receive(protocol::controllerEvent("other", 5));
                recovering.receive(protocol::controllerEvent("me", 6));
                answer(idle);
            } else if (scenario == "replaced") {
                reception.enable(other, fixture);
                test.expect(status.state == "draining" && calls("thread/read") == 1, "replacement drains the previous read");
                answer(idle);
                test.expect(calls("thread/read") == 2 && requests.back().at("params") == Json{{"threadId", "beta"}},
                            "late read cannot confirm a replacement ID");
                reject();
            } else if (scenario == "new during read" || scenario == "cold new") {
                reception.enable(creating, fixture, "procedure B");
                test.expect(!status.active() && calls("thread/start") == 1, scenario + ": immediately refuse new during recovery");
                answer(idle);
            } else {
                if (scenario == "active") {
                    answer({{"thread", {{"id", "alpha"}, {"status", {{"type", "active"}}}}}});
                } else {
                    answer(idle);
                }
                test.expect(requests.back().at("method") == "mcpServerStatus/list" &&
                                requests.back().at("params").at("threadId") == "alpha" && !reception.specialized() && status.reason.empty(),
                            scenario + ": a confirmed ID carries no evidence of the original procedure");
                if (scenario == "discovery failure") {
                    reject();
                    test.expect(!status.active() && calls("mcpServer/tool/call") == 0, "discovery failure after identity confirmation");
                } else {
                    answer({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
                    test.expect(status.state == "receiving" && requests.back().at("params").at("tool") == "next" &&
                                    requests.back().at("params").at("threadId") == "alpha",
                                scenario + ": reception resumes on the confirmed conversation");
                    answer(sample("recovered"));
                    test.expect(status.accepted == 1 && status.started == 0 && status.binding.conversation == "alpha",
                                scenario + ": the confirmed binding accepts a real sample without inference");
                    reception.disable();
                }
            }
        }
        const bool confirmed = scenario == "cold success" || scenario == "active" || scenario == "discovery failure";
        test.expect(confirmed || (status.state == "suspended" && status.reason.find("unresolved") != std::string::npos),
                    scenario + ": failed recovery exposes the unresolved creation before any retry");
        const auto startsBeforeRetry = calls("thread/start");
        test.expect(startsBeforeRetry == 1 && status.uncertain == 1, scenario + ": recovery itself never creates a conversation");
        reception.enable(creating, fixture, scenario == "empty ID" ? "procedure A" : "procedure B");
        if (confirmed) {
            test.expect(calls("thread/start") == 2 && requests.back().at("params").at("developerInstructions") == "procedure B" &&
                            status.state == "checking" && !reception.specialized(),
                        scenario + ": an intentional creation is possible after confirmation");
        } else {
            const auto attempts = calls("thread/start");
            test.expect(attempts == 1, "lost creation, " + scenario + ", new: thread/start count = " + std::to_string(attempts));
            const auto refused = status.refused;
            reception.enable(creating, fixture, "procedure A");
            test.expect(calls("thread/start") == 1 && calls("mcpServerStatus/list") == 0 && calls("mcpServer/tool/call") == 0 &&
                            status.state == "suspended" && status.reason.find("unresolved") != std::string::npos && status.uncertain == 1 &&
                            status.refused == refused + 1 && !reception.specialized(),
                        scenario + ": refusals preserve a single unresolved outcome without consumption");
        }
    }

    bool generationReady = false;
    armFixture();
    events.onChange([&](const auto&, const auto*) {
        generationReady = sdk.providerReady() && sdk.providerGeneration() == 6;
    });
    sdk.receive(protocol::providerEvent("ready", 6, 12));
    test.expect(generationReady && !events.status().active(), "provider replacement is visible before invalidation callbacks");
    events.onChange({});
    {
        codex::frontend::CodexBridge temporary([](const Json&) {
            return true;
        });
        temporary.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 1));
        temporary.receive(protocol::providerEvent("ready", 1, 2));
        temporary.observations().enable(binding, fixture);
        test.expect(temporary.observations().status().state == "checking", "destruction with a pending read requires no live observer");
    }
    events.disable();
    events.suspend();
    events.resume();
    test.expect(events.status().state == "disabled", "suspend and resume cannot recreate disabled authority");
    armFixture();
    const auto discarded = events.status().stale;
    count = requests.size();
    events.suspend();
    events.resume();
    test.expect(events.status().state == "draining", "resume waits for the admitted consume");
    events.disable();
    events.suspend();
    events.resume();
    reply(sample("disabled-late"));
    test.expect(requests.size() == count && events.status().state == "disabled" && events.status().stale == discarded + 1,
                "disabling during drain wins over suspend, resume and stale completion");
    sdk.transportDisconnected("between grants");
    events.suspend();
    events.resume();
    sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 13));
    sdk.receive(protocol::providerEvent("ready", 7, 14));
    test.expect(events.status().state == "disabled" && requests.size() == count, "reconnection cannot revive disabled authority");
    events.enable(creating, fixture);
    const auto creation = requests.back().at("id");
    events.enable(creating, fixture);
    respond(creation, {{"thread", {{"id", "alpha"}}}});
    test.expect(requests.back().at("method") == "thread/read" && requests.back().at("params").at("threadId") == "alpha",
                "repeating a grant during creation reuses the admitted creation in the same workspace");
    events.disable();
    thread("idle");

    std::vector<int> sequence;
    events.onChange([&, n = 0](const auto& status, const auto*) mutable {
        sequence.push_back(++n);
        if (n == 2) {
            events.onChange([&](const auto&, const auto*) {
                sequence.push_back(3);
                events.onChange({});
            });
            events.disable();
            test.expect(status.state == "receiving" && events.status().state == "disabled",
                        "a live invocation keeps its snapshot across replacement and nested notification");
        }
    });
    armFixture();
    test.expect(sequence == std::vector<int>{1, 2, 3}, "observation registration retains mutable state until replaced");
    events.disable();
    reply(sample("retired"));
    test.expect(sequence.size() == 3, "unregistered receiver stays retired through late completion");
    events.onChange({});

    // The response identifies the submitted turn. Notifications can win the race to the frontend.
    const auto terminal = [&](const std::string& id, const std::string& status) {
        notification("turn/completed", {{"turn", {{"id", id}, {"status", status}}}});
    };
    const auto started = [&](const std::string& id) {
        notification("turn/started", {{"turn", {{"id", id}}}});
    };
    const auto activity = [&](const std::string& type) {
        notification("thread/status/changed", {{"status", {{"type", type}}}});
    };
    const auto otherThread = [&](const std::string& id) {
        const Json params{{"threadId", "beta"}, {"turn", {{"id", id}, {"status", "completed"}}}};
        sdk.receive({{"kind", "appserver"}, {"payload", {{"method", "turn/completed"}, {"params", params}}}});
    };
    const auto acknowledge = [&](Json request, const std::string& id) {
        respond(request, {{"turn", {{"id", id}, {"status", "inProgress"}}}});
    };
    const auto ordinaryStart = [&] {
        return sdk.turnStart(codex::generated::v2::TurnStartParams(ordinary.at("params")), {});
    };
    const auto checkRead = [&](std::size_t before) {
        test.expect(requests.size() == before + 1 && requests.back().at("method") == "thread/read",
                    "final resolved operation releases exactly one fresh idle check");
        events.disable();
        if (requests.size() > before) {
            thread("idle");
        }
    };
    armFixture();
    auto ambiguous = ordinary;
    ambiguous["result"] = Json::object();
    const auto rawWait = requests.back().at("id");
    count = requests.size();
    test.expect(!sdk.sendRawJson(ambiguous) && requests.size() == count, "ambiguous turn is never handed off");
    respond(rawWait, sample("admission"));
    checkRead(count);

    binding.policy = "context";
    const auto finishRead = [&](std::size_t before, const std::string& scenario) {
        const bool reading = requests.size() == before + 1 && requests.back().at("method") == "thread/read";
        test.expect(reading, scenario + " reaches one fresh eligibility read");
        if (reading) {
            thread("idle");
            test.expect(requests.back().at("method") == "thread/inject_items", scenario + " releases the held observation");
            if (requests.back().at("method") == "thread/inject_items") {
                reply(Json::object());
            }
        }
        events.disable();
    };

    for (bool resume : {false, true}) {
        for (const std::string snapshot : {"active", "idle"}) {
            events.enable(binding, fixture);
            if (resume) {
                events.suspend();
                events.resume();
                thread("active");
                test.expect(requests.back().at("method") == "thread/read", "resume drains the retired resolution before reading");
            }
            const auto resolution = requests.back().at("id");
            const auto user = ordinaryStart();
            started("settling");
            terminal("settling", "completed");
            activity("idle");
            respond(resolution, {{"thread", {{"id", "alpha"}, {"status", {{"type", snapshot}}}}}});
            reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
            count = requests.size();
            reply(sample("snapshot"));
            test.expect(requests.size() == count, "terminal and read cannot settle an outstanding ordinary submission");
            acknowledge(user, "settling");
            finishRead(count, (resume ? "resumed " : "initial ") + snapshot + " snapshot after terminal and idle");
        }
    }

    for (const std::string stage : {"resolution", "eligibility"}) {
        for (const std::string change : {"idle", "active", "terminal", "unrelated", "later"}) {
            const bool initial = stage == "resolution";
            if (initial) {
                events.enable(binding, fixture);
            } else {
                armFixture();
                reply(sample("awaiting recheck"));
            }
            const auto name = stage + " " + change;
            if (change == "active" || change == "idle") {
                activity(change);
            } else if (change == "terminal") {
                started("ended");
                terminal("ended", "completed");
            } else if (change == "unrelated") {
                otherThread("ended");
            }
            count = requests.size();
            thread(change == "active" ? "idle" : "active");
            if (initial) {
                reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
                count = requests.size();
                reply(sample("after resolution"));
            }
            if (change == "active" || change == "unrelated" || change == "later") {
                test.expect(requests.size() == count && events.status().state == "deferred", name + " preserves real activity");
                activity("idle");
            }
            finishRead(count, name);
        }
    }

    for (bool loading : {true, false}) {
        events.enable(binding, fixture);
        if (loading) {
            thread("notLoaded");
            test.expect(requests.back().at("method") == "thread/resume", "resolving an unloaded thread requests its exact ID");
        }
        started("loaded");
        terminal("loaded", "completed");
        activity("idle");
        count = requests.size();
        thread(loading ? "active" : "notLoaded");
        test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                    "a superseded loading snapshot requires a fresh read before discovery");
        events.disable();
        if (requests.size() > count) {
            thread("idle");
        }
    }

    for (const std::string stage : {"initial", "resumed", "eligibility"}) {
        for (const std::string snapshot : {"active", "idle", "notLoaded"}) {
            for (bool live : {true, false}) {
                const auto scenario = stage + " " + snapshot + (live ? " after new work" : " after settlement");
                if (stage == "eligibility") {
                    armFixture();
                    reply(sample(scenario));
                } else {
                    events.enable(binding, fixture);
                    if (stage == "resumed") {
                        events.suspend();
                        events.resume();
                        thread("active");
                    }
                }
                test.expect(requests.back().at("method") == "thread/read", scenario + " begins with a read");
                started("newer");
                if (!live) {
                    terminal("newer", "completed");
                }
                activity("idle");
                const auto prior = events.status();
                count = requests.size();
                thread(snapshot);
                if (stage != "eligibility") {
                    if (snapshot == "notLoaded") {
                        test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                                    scenario + " verifies loading before discovery");
                        thread("idle");
                    }
                    test.expect(requests.back().at("method") == "mcpServerStatus/list", scenario + " resolves the correct source");
                    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
                    count = requests.size();
                    reply(sample(scenario));
                }
                test.expect(events.status().active() && events.status().dropped == prior.dropped &&
                                events.status().refused == prior.refused,
                            scenario + " cannot discard the observation");
                if (live) {
                    test.expect(requests.size() == count && events.status().state == "deferred", scenario + " cannot retire a named turn");
                    terminal("newer", "completed");
                }
                const bool premature = requests.size() > count && requests.back().at("method") == "thread/inject_items";
                finishRead(count, scenario);
                if (premature) {
                    reply(Json::object());
                }
            }
        }
    }

    for (bool foreign : {false, true}) {
        armFixture();
        reply(sample("unavailable"));
        if (foreign) {
            otherThread("irrelevant");
        }
        const auto prior = events.status();
        count = requests.size();
        thread("notLoaded");
        test.expect(requests.size() == count && events.status().reason == "conversation unavailable" &&
                        events.status().dropped == prior.dropped + 1 && events.status().refused == prior.refused + 1,
                    "current unavailable conversation fails closed even when another thread changes");
        events.disable();
    }

    armFixture();
    reply(sample("wrong conversation"));
    activity("idle");
    count = requests.size();
    reply({{"thread", {{"id", "beta"}, {"status", {{"type", "idle"}}}}}});
    test.expect(!events.status().active() && events.status().reason == "conversation unavailable" && requests.size() == count,
                "a superseded read still has to identify the authorized conversation");

    armFixture();
    reply(sample("foreign activity"));
    otherThread("other");
    count = requests.size();
    thread("idle");
    test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/inject_items",
                "unrelated terminal activity does not require another read");
    reply(Json::object());
    events.disable();

    armFixture();
    reply(sample("one conflicting read"));
    activity("idle");
    count = requests.size();
    thread("notLoaded");
    test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read", "superseded availability is rechecked");
    if (requests.size() > count) {
        thread("active");
        test.expect(requests.size() == count + 1 && events.status().state == "deferred", "stable active recheck stops reconciliation");
        activity("idle");
        finishRead(count + 1, "idle after stable active recheck");
    }
    events.disable();

    armFixture();
    reply(sample("during eligibility"));
    started("during eligibility");
    activity("idle");
    count = requests.size();
    thread("idle");
    test.expect(requests.size() == count, "idle snapshot and status cannot clear a newer named live turn");
    terminal("during eligibility", "completed");
    finishRead(count, "newer identified turn");

    const Json interrupt{
        {"jsonrpc", "2.0"}, {"id", 321}, {"method", "turn/interrupt"}, {"params", {{"threadId", "alpha"}, {"turnId", "interrupted"}}}};
    for (const std::string phase : {"before", "during", "ack-first", "ack-last", "after", "refused", "retired-refusal", "overlap"}) {
        for (bool raw : {false, true}) {
            armFixture();
            started("interrupted");
            const auto wait = requests.back().at("id");
            if (phase == "before") {
                terminal("interrupted", "completed");
            } else {
                reply(sample("before interrupt"));
            }
            const bool accept = phase != "refused" && phase != "retired-refusal";
            const bool synchronous = phase == "ack-first" || phase == "ack-last";
            const auto scenario = (raw ? "raw " : "typed ") + phase;
            int responses = 0;
            count = requests.size();
            sdk.setSender([&](const Json& envelope) {
                const auto message = envelope.at("payload");
                const bool interrupting = message.at("method") == "turn/interrupt";
                if (interrupting) {
                    if (phase == "ack-first") {
                        respond(message.at("id"), Json::object());
                    }
                    if (phase == "overlap") {
                        started("independent");
                    }
                    if (synchronous || phase == "during" || phase == "retired-refusal" || phase == "overlap") {
                        terminal("interrupted", "interrupted");
                    }
                    if (phase == "ack-last") {
                        respond(message.at("id"), Json::object());
                    }
                } else {
                    requests.push_back(message);
                }
                return !interrupting || accept;
            });
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt) == accept, scenario + " reports the sender decision");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), [&](auto& response) {
                    ++responses;
                    test.expect(static_cast<bool>(response) == accept, scenario + " delivers the actual transport result");
                });
            }
            sdk.setSender(send);
            if (phase == "before") {
                respond(wait, sample("after terminal"));
            }
            if (accept && !synchronous) {
                test.expect(requests.size() == count, scenario + " remains coordinated until acknowledgement");
                respond(id, Json::object());
            }
            if (phase == "after" || phase == "refused" || phase == "overlap") {
                test.expect(requests.size() == count, scenario + " cannot retire a live turn");
                terminal(phase == "overlap" ? "independent" : "interrupted", "completed");
            }
            test.expect(responses == (raw ? 0 : 1), scenario + " completes once");
            finishRead(count, scenario);
        }
    }

    // The controller can already know the turn when the observation grant starts.
    for (const std::string phase : {"before", "during", "ack-first", "ack-last", "after", "overlap"}) {
        for (bool raw : {false, true}) {
            const auto scenario = (raw ? "existing raw " : "existing typed ") + phase;
            const auto user = ordinaryStart();
            acknowledge(user, "interrupted");
            started("interrupted");
            events.enable(binding, fixture);
            activity("active");
            thread("active");
            reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
            const auto wait = requests.back().at("id");
            if (phase == "before") {
                terminal("interrupted", "completed");
            } else if (phase == "overlap") {
                started("concurrent");
            }
            sdk.setSender([&](const Json& envelope) {
                const auto& message = envelope.at("payload");
                if (message.at("method") == "turn/interrupt") {
                    if (phase == "ack-first") {
                        respond(message.at("id"), Json::object());
                    }
                    if (phase == "during" || phase == "ack-last") {
                        terminal("interrupted", "interrupted");
                    }
                    if (phase == "ack-last") {
                        respond(message.at("id"), Json::object());
                    }
                } else {
                    requests.push_back(message);
                }
                return true;
            });
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt), scenario + " handed off");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
            }
            sdk.setSender(send);
            count = requests.size();
            if (phase != "ack-first" && phase != "ack-last") {
                respond(id, Json::object());
            }
            activity("idle");
            respond(wait, sample("held across idle"));
            if (phase == "overlap") {
                terminal("concurrent", "completed");
            }
            if (phase == "after" || phase == "overlap" || phase == "ack-first") {
                test.expect(requests.size() == count && events.status().reason == "cancelling", scenario + " waits for its own terminal");
                terminal("interrupted", "interrupted");
            }
            finishRead(count, scenario);
        }
    }

    for (const std::string blocker : {"snapshot", "activity", "live", "cancelling", "pending", "none"}) {
        for (const std::string method : {"turn/start", "turn/interrupt", "thread/list"}) {
            for (bool raw : {false, true}) {
                const auto scenario = blocker + (raw ? " raw refusal " : " typed refusal ") + method;
                armFixture();
                const auto wait = requests.back().at("id");
                std::vector<std::string> pending;
                if (blocker == "live" || blocker == "cancelling" || blocker == "none") {
                    started("interrupted");
                    if (blocker == "cancelling") {
                        test.expect(sdk.sendRawJson(interrupt), "first interruption accepted");
                        respond(interrupt.at("id"), Json::object());
                    }
                } else if (blocker == "activity") {
                    activity("active");
                } else if (blocker == "pending") {
                    pending = {ordinaryStart(), ordinaryStart()};
                }
                respond(wait, sample("temporary refusal"));
                if (blocker == "snapshot") {
                    thread("active");
                }
                count = requests.size();
                const auto prior = events.status();
                int attempts = 0;
                int errors = 0;
                const auto failure = [&](auto& response) {
                    if (response.jsonRpcErrorCode() == -32020) {
                        ++errors;
                    }
                };
                sdk.setSender([&](const Json& envelope) {
                    const auto& message = envelope.at("payload");
                    ++attempts;
                    const bool releasing = blocker == "none";
                    const bool accepted = releasing && message.at("method") == "thread/read";
                    if (accepted) {
                        requests.push_back(message);
                    } else if (releasing && message.at("method") == method) {
                        terminal("interrupted", "completed");
                    }
                    return accepted;
                });
                if (raw) {
                    const auto request = method == "turn/start"       ? ordinary
                                         : method == "turn/interrupt" ? interrupt
                                                                      : Json{{"jsonrpc", "2.0"}, {"id", 81}, {"method", method}};
                    test.expect(!sdk.sendRawJson(request), scenario + " raw refusal returned");
                } else if (method == "turn/start") {
                    sdk.turnStart(codex::generated::v2::TurnStartParams(ordinary.at("params")), failure);
                } else if (method == "turn/interrupt") {
                    sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), failure);
                } else {
                    sdk.threadList(codex::generated::v2::ThreadListParams(Json::object()), failure);
                }
                sdk.setSender(send);
                test.expect(errors == (raw ? 0 : 1), scenario + " one refusal per typed call");
                test.expect(attempts == (blocker == "none" ? 2 : 1), scenario + " reads only after the final hold retires");
                if (blocker != "none") {
                    test.expect(requests.size() == count && events.status().state == "deferred" && events.status().reason == prior.reason &&
                                    events.status().dropped == prior.dropped && events.status().refused == prior.refused,
                                scenario + " preserves the independent hold");
                    if (blocker == "snapshot" || blocker == "activity") {
                        activity("idle");
                    } else if (blocker == "pending") {
                        acknowledge(pending.front(), "one");
                        terminal("one", "completed");
                        test.expect(requests.size() == count, scenario + " still has a pending start");
                        acknowledge(pending.back(), "two");
                        terminal("two", "completed");
                    } else {
                        terminal("interrupted", "completed");
                    }
                }
                finishRead(count, scenario);
            }
        }
    }

    for (bool raw : {false, true}) {
        for (auto foreign : {ordinary, interrupt}) {
            armFixture();
            reply(sample("deferred elsewhere"));
            thread("active");
            count = requests.size();
            foreign["params"]["threadId"] = "beta";
            writable = false;
            if (raw) {
                test.expect(!sdk.sendRawJson(foreign), "unrelated transport refuses");
            } else if (foreign.at("method") == "turn/start") {
                sdk.turnStart(codex::generated::v2::TurnStartParams(foreign.at("params")), {});
            } else {
                sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(foreign.at("params")), {});
            }
            writable = true;
            test.expect(events.status().state == "deferred" && requests.size() == count,
                        "unrelated refusal cannot reconsider deferred data");
            activity("idle");
            finishRead(count, "unrelated refusal");
        }

        armFixture();
        const auto oldWait = requests.back().at("id");
        sdk.setSender([&](const Json& envelope) {
            if (envelope.at("payload").at("method") == "turn/interrupt") {
                events.disable();
                events.enable(binding, fixture);
            } else {
                requests.push_back(envelope.at("payload"));
            }
            return true;
        });
        Json id = interrupt.at("id");
        if (raw) {
            test.expect(sdk.sendRawJson(interrupt), "grant replaced during accepted handoff");
        } else {
            id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
        }
        respond(id, Json::object());
        respond(oldWait, sample("withdrawn"));
        thread("idle");
        reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
        count = requests.size();
        reply(sample("replacement"));
        finishRead(count, "an older interrupt cannot mark a replacement as cancelling");
        sdk.setSender(send);
    }

    binding.policy = "turn";
    armFixture();
    const auto waiting = requests.back().at("id");
    const auto early = ordinaryStart();
    const auto later = ordinaryStart();
    count = requests.size();
    respond(waiting, sample("overlap"));
    activity("active");
    started("first-early");
    terminal("first-early", "completed");
    terminal("first-early", "completed");
    activity("idle");
    started("second-early");
    acknowledge(early, "first-early");
    terminal("second-early", "interrupted");
    terminal("unrelated", "completed");
    test.expect(requests.size() == count, "terminal events and idle do not discharge an unacknowledged submission");
    acknowledge(later, "second-early");
    checkRead(count);

    armFixture();
    const auto held = requests.back().at("id");
    const auto firstPending = ordinaryStart();
    const auto secondPending = ordinaryStart();
    respond(held, sample("out-of-order"));
    count = requests.size();
    terminal("old", "completed");
    started("live");
    otherThread("live");
    acknowledge(secondPending, "live");
    acknowledge(firstPending, "old");
    terminal("old", "completed");
    activity("idle");
    test.expect(requests.size() == count, "an older acknowledgement and foreign, duplicate or idle events cannot retire live work");
    terminal("live", "completed");
    checkRead(count);

    armFixture();
    const auto waitAck = requests.back().at("id");
    test.expect(sdk.sendRawJson(ordinary), "admit raw turn for terminal-first ordering");
    respond(waitAck, sample("raw"));
    count = requests.size();
    terminal("raw", "failed");
    acknowledge(41, "raw");
    test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                "a late raw acknowledgement cannot reactivate a completed turn");
    if (requests.size() > count) {
        thread("idle");
        test.expect(requests.back().at("method") == "turn/start", "deferred observation proceeds after final eligibility read");
        reply({{"turn", {{"id", "after-raw"}}}});
        terminal("after-raw", "completed");
    }
    events.disable();

    armFixture();
    const auto waitParallel = requests.back().at("id");
    const auto a = ordinaryStart();
    const auto b = ordinaryStart();
    respond(waitParallel, sample("parallel"));
    count = requests.size();
    acknowledge(a, "pending-a");
    acknowledge(b, "pending-b");
    terminal("pending-a", "completed");
    activity("idle");
    test.expect(requests.size() == count, "completion of one acknowledged submission cannot erase a second identified turn");
    terminal("pending-b", "completed");
    checkRead(count);

    armFixture();
    const auto waitBurst = requests.back().at("id");
    std::vector<std::string> submissions;
    for (int i = 0; i < 4; ++i) {
        submissions.push_back(ordinaryStart());
    }
    respond(waitBurst, sample("drain"));
    count = requests.size();
    terminal("pre-existing", "completed");
    for (const auto& submission : submissions) {
        terminal(submission, "completed");
        acknowledge(submission, submission);
    }
    checkRead(count);

    armFixture();
    const auto during = requests.back().at("id");
    activity("active");
    respond(during, sample("anonymous"));
    count = requests.size();
    activity("idle");
    checkRead(count);

    armFixture();
    const auto heldInterrupt = requests.back().at("id");
    started("cancel-first");
    const auto interrupted =
        sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams({{"threadId", "alpha"}, {"turnId", "cancel-first"}}), {});
    respond(heldInterrupt, sample("cancel"));
    count = requests.size();
    terminal("cancel-first", "interrupted");
    test.expect(requests.size() == count, "terminal before interrupt response keeps the interrupt pending");
    respond(interrupted, Json::object());
    checkRead(count);

    for (const std::string outcome : {"completed", "failed", "interrupted", "unknown"}) {
        armFixture();
        reply(sample("event-" + outcome));
        thread("idle");
        const auto submission = requests.back().at("id");
        const auto before = events.status();
        const auto id = "turn-" + outcome;
        activity("active");
        started(id);
        if (outcome == "failed") {
            events.disable();
        } else if (outcome == "interrupted") {
            events.suspend();
        }
        otherThread(id);
        terminal(id, outcome);
        terminal(id, outcome);
        terminal("different", "completed");
        activity("idle");
        test.expect(events.status().started == before.started, "no event attribution before successful correlation");
        acknowledge(submission, id);
        const auto& status = events.status();
        test.expect(status.started == before.started + 1 && status.completed == before.completed + (outcome == "completed") &&
                        status.interrupted == before.interrupted + (outcome == "interrupted") &&
                        status.failed == before.failed + (outcome == "failed") &&
                        status.uncertain == before.uncertain + (outcome == "unknown"),
                    "terminal before event acknowledgement settles the matching outcome once, even after disarm");
        test.expect(status.active() == (outcome == "completed" || outcome == "unknown"), "accounting cannot revive withdrawn authority");
        const auto settled = status;
        terminal(id, outcome);
        acknowledge(submission, id);
        test.expect(status.completed == settled.completed && status.failed == settled.failed && status.interrupted == settled.interrupted &&
                        status.uncertain == settled.uncertain && status.started == settled.started,
                    "duplicate terminal and retired acknowledgement cannot charge a second outcome");
        events.disable();
    }

    armFixture();
    reply(sample("no-id"));
    thread("idle");
    const auto noId = events.status();
    reply({{"turn", {{"id", ""}}}});
    test.expect(!events.status().active() && events.status().uncertain == noId.uncertain + 1 && events.status().started == noId.started,
                "a missing acknowledged identity disarms without fabricating a start");

    armFixture();
    reply(sample("mismatched"));
    thread("idle");
    const auto ambiguity = events.status();
    for (const auto* unrelated : {"previous", "foreign", "one-too-many"}) {
        terminal(unrelated, "completed");
    }
    reply({{"turn", {{"id", "unmatched"}}}});
    test.expect(events.status().uncertain == ambiguity.uncertain + 1 && events.status().started == ambiguity.started + 1 &&
                    events.status().state == "suspended",
                "excess unrelated outcomes fail closed without a guessed terminal result or another submission");

    armFixture();
    reply(sample("before-refusal"));
    thread("idle");
    const auto refusedBefore = events.status();
    terminal("somebody-else", "completed");
    const auto refusedId = requests.back().at("id");
    sdk.receive({{"kind", "appserver"}, {"payload", protocol::jsonRpcError(refusedId, -32001, "refused")}});
    test.expect(events.status().refused == refusedBefore.refused + 1 && events.status().started == refusedBefore.started &&
                    events.status().completed == refusedBefore.completed && !events.status().active(),
                "a refused start never inherits an unrelated terminal");

    armFixture();
    reply(sample("retired-generation"));
    thread("idle");
    const auto replaced = requests.back().at("id");
    terminal("reused", "failed");
    const auto lostBefore = events.status();
    sdk.receive(protocol::providerEvent("ready", 8, 15));
    acknowledge(replaced, "reused");
    test.expect(events.status().uncertain == lostBefore.uncertain + 1 && events.status().started == lostBefore.started,
                "generation loss before acknowledgement leaves exactly one uncertain submission");
    armFixture();
    reply(sample("new-generation"));
    thread("idle");
    reply({{"turn", {{"id", "reused"}}}});
    test.expect(events.status().failed == lostBefore.failed, "unmatched evidence never crosses provider generations");
    terminal("reused", "completed");
    test.expect(events.status().completed == lostBefore.completed + 1, "new generation correlates its own actual outcome");
    events.disable();

    // The acknowledged event is still awaiting its outcome when the same controller resumes reception.
    for (const std::string phase : {"quiet", "resolution", "handoff", "foreign", "terminal-first", "refused"}) {
        for (bool raw : {false, true}) {
            const auto scenario = (raw ? "raw resumed event " : "typed resumed event ") + phase;
            const auto prior = events.status();
            armFixture();
            reply(sample("T"));
            thread("idle");
            test.expect(requests.back().at("method") == "turn/start", scenario + " submits T");
            acknowledge(requests.back().at("id"), "interrupted");
            started("interrupted");
            events.suspend();
            events.resume();
            if (phase == "resolution" || phase == "terminal-first") {
                activity("active");
            }
            thread("active");
            reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
            const auto wait = requests.back().at("id");
            sdk.setSender([&](const Json& envelope) {
                if (envelope.at("payload").at("method") == "turn/interrupt") {
                    if (phase == "handoff") {
                        activity("active");
                    } else if (phase == "foreign") {
                        const Json params{{"threadId", "beta"}, {"status", {{"type", "active"}}}};
                        sdk.receive({{"kind", "appserver"}, {"payload", {{"method", "thread/status/changed"}, {"params", params}}}});
                    }
                }
                return phase != "refused";
            });
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt) == (phase != "refused"), scenario + " reports interrupt admission");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
            }
            sdk.setSender(send);
            if (phase != "terminal-first" && phase != "refused") {
                respond(id, Json::object());
            }
            count = requests.size();
            respond(wait, sample("U"));
            activity("idle");
            otherThread("interrupted");
            test.expect(requests.size() == count && events.status().reason == (phase == "refused" ? "active turn" : "cancelling"),
                        scenario + " holds U until T settles");
            const auto advance = [&] {
                test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                            scenario + " requires fresh eligibility for U");
                thread("idle");
                test.expect(requests.back().at("method") == "turn/start" &&
                                Json::parse(requests.back().at("params").at("toolOutput").at("output").get<std::string>()).at("key") == "U",
                            scenario + " releases U exactly once");
                acknowledge(requests.back().at("id"), "successor");
            };
            const bool premature = requests.size() > count;
            if (premature) {
                advance();
            }
            const auto outcome = phase == "refused" ? "completed" : "interrupted";
            terminal("interrupted", outcome);
            terminal("interrupted", outcome);
            if (phase == "terminal-first") {
                test.expect(requests.size() == count, scenario + " still awaits interrupt acknowledgement");
                respond(id, Json::object());
            }
            if (!premature) {
                advance();
            }
            terminal("successor", "completed");
            const auto& status = events.status();
            test.expect(status.started == prior.started + 2 && status.interrupted == prior.interrupted + (phase != "refused") &&
                            status.completed == prior.completed + 1 + (phase == "refused") && status.uncertain == prior.uncertain &&
                            status.dropped == prior.dropped && requests.size() == count + 2,
                        scenario + " accounts for T and U once each without uncertainty or loss");
            events.disable();
        }
    }

    // Ending a grant does not complete runtime work. Drive the sender and the receiver independently.
    const auto resolveOn = [&](const std::string& conversation) {
        const auto& request = requests.back();
        test.expect(request.at("method") == "thread/read" && request.at("params").at("threadId") == conversation,
                    "read the explicitly selected conversation " + conversation);
        reply({{"thread", {{"id", conversation}, {"status", {{"type", "idle"}}}}}});
    };
    const auto discoverOn = [&](const std::string& conversation) {
        resolveOn(conversation);
        reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
        test.expect(requests.back().at("method") == "mcpServer/tool/call" && requests.back().at("params").at("tool") == "next",
                    "explicit grant permits reception on " + conversation);
    };
    const auto submitOn = [&](const std::string& conversation, const std::string& turn) {
        resolveOn(conversation);
        test.expect(requests.back().at("method") == "turn/start" && requests.back().at("params").at("threadId") == conversation,
                    "submit to " + conversation + " after the eligibility response");
        acknowledge(requests.back().at("id"), turn);
    };
    for (bool raw : {false, true}) {
        for (bool late : {false, true}) {
            const auto scenario = std::string(raw ? "raw " : "typed ") + (late ? "late" : "early") + " interrupt acknowledgement";
            armFixture();
            const auto wait = requests.back().at("id");
            acknowledge(ordinaryStart(), "interrupted");
            started("interrupted");
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt), scenario + " admitted");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
            }
            if (!late) {
                respond(id, Json::object());
            }
            events.suspend();
            events.resume();
            respond(wait, sample("withdrawn"));
            discoverOn("alpha");
            if (late) {
                respond(id, Json::object());
            }
            count = requests.size();
            reply(sample("after resume"));
            activity("idle");
            const bool premature = requests.size() > count;
            if (premature) {
                resolveOn("alpha");
                submitOn("alpha", "automatic");
            }
            test.expect(!premature && events.status().reason == "cancelling", scenario + " holds through idle until T terminates");
            terminal("interrupted", "interrupted");
            if (!premature) {
                submitOn("alpha", "automatic");
            }
            terminal("automatic", "completed");
            events.disable();
        }
    }

    // Keep only runtime facts across explicit changes of authority or binding.
    for (const std::string transition : {"disable", "replace", "handoff", "controller", "unseen", "refused", "overlap", "settled"}) {
        for (bool raw : {false, true}) {
            const auto scenario = transition + (raw ? " raw" : " typed");
            armFixture();
            const auto wait = requests.back().at("id");
            if (transition != "unseen") {
                started("interrupted");
            }
            if (transition == "overlap") {
                started("also-live");
            }
            if (transition == "handoff") {
                sdk.setSender([&](const Json& envelope) {
                    const bool sent = send(envelope);
                    events.enable(binding, fixture);
                    return sent;
                });
            }
            writable = transition != "refused";
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt) == writable, scenario + " consistent handoff result");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
            }
            writable = true;
            sdk.setSender(send);
            if (transition == "replace") {
                events.enable(binding, fixture);
            } else if (transition != "handoff") {
                if (transition == "disable") {
                    events.disable();
                } else if (transition == "controller") {
                    test.expect(sdk.releaseController(), "release without terminating ordinary work");
                    sdk.receive(protocol::controllerEvent("other", 16));
                    sdk.receive(protocol::controllerEvent("me", 17));
                } else {
                    events.suspend();
                }
                count = requests.size();
                if (transition == "settled") {
                    terminal("interrupted", "interrupted");
                }
                test.expect(!events.status().active() && requests.size() == count, scenario + " never restores permission implicitly");
                events.enable(binding, fixture);
            }
            respond(wait, sample("retired"));
            discoverOn("alpha");
            count = requests.size();
            reply(sample("armed"));
            if (transition != "refused") {
                test.expect(requests.size() == count, scenario + " still awaits the interrupt result");
                respond(id, Json::object());
            }
            if (transition != "settled") {
                activity("idle");
                otherThread("interrupted");
                test.expect(requests.size() == count && events.status().reason == (transition == "refused" ? "active turn" : "cancelling"),
                            scenario + " preserves the live target across rearming");
                terminal("interrupted", "interrupted");
                if (transition == "overlap") {
                    test.expect(requests.size() == count, "independent turn outlives interruption");
                    terminal("also-live", "completed");
                }
            }
            submitOn("alpha", "after-interrupt");
            terminal("after-interrupt", "completed");
            events.disable();
        }
    }

    auto second = binding;
    second.conversation = "beta";
    armFixture();
    const auto oldReception = requests.back().at("id");
    started("interrupted");
    test.expect(sdk.sendRawJson(interrupt), "interrupt admitted before switching conversations");
    events.enable(second, fixture);
    respond(interrupt.at("id"), Json::object());
    respond(oldReception, sample("discard"));
    discoverOn("beta");
    reply(sample("unrelated B"));
    submitOn("beta", "interrupted");
    otherThread("interrupted");
    events.enable(binding, fixture);
    discoverOn("alpha");
    count = requests.size();
    reply(sample("return to A"));
    test.expect(requests.size() == count && events.status().reason == "cancelling", "same ID on B cannot retire cancellation on A");
    terminal("interrupted", "interrupted");
    submitOn("alpha", "return");
    terminal("return", "completed");
    events.disable();

    for (bool late : {false, true}) {
        for (const std::string outcome : {"completed", "failed", "interrupted"}) {
            const auto scenario = outcome + (late ? " with outstanding acknowledgement" : " with prior acknowledgement");
            const auto prior = events.status();
            armFixture();
            reply(sample("A/T"));
            resolveOn("alpha");
            const auto submission = requests.back().at("id");
            if (!late) {
                acknowledge(submission, "T");
            }
            events.enable(second, fixture);
            if (late) {
                acknowledge(submission, "T");
            }
            discoverOn("beta");
            count = requests.size();
            reply(sample("B/U"));
            const bool premature = requests.size() > count;
            if (premature) {
                submitOn("beta", "U");
            }
            test.expect(!premature && events.status().state == "deferred", scenario + " defers B/U");
            test.expect(events.status().uncertain == prior.uncertain, scenario + " does not charge uncertainty for replacement");
            terminal("T", outcome);
            if (!premature) {
                submitOn("beta", "U");
            }
            terminal("T", outcome);
            otherThread("U");
            const auto& status = events.status();
            test.expect(status.started == prior.started + 2 && status.completed == prior.completed + 1 + (outcome == "completed") &&
                            status.failed == prior.failed + (outcome == "failed") &&
                            status.interrupted == prior.interrupted + (outcome == "interrupted") && status.uncertain == prior.uncertain,
                        scenario + " preserves both actual outcomes");
            events.disable();
        }
    }

    for (const std::string policy : {"display", "context", "turn"}) {
        const auto prior = events.status();
        armFixture();
        reply(sample("T"));
        submitOn("alpha", "T");
        second.policy = policy;
        events.enable(second, fixture);
        discoverOn("beta");
        count = requests.size();
        reply(sample("independent"));
        if (policy == "display") {
            test.expect(requests.size() == count && events.status().state == "cooldown" && events.status().accepted == prior.accepted + 2,
                        "display remains available while a different conversation is running");
        } else if (policy == "context") {
            resolveOn("beta");
            test.expect(requests.back().at("method") == "thread/inject_items" && requests.back().at("params").at("threadId") == "beta",
                        "eligible context on B requires no new turn identity");
            reply(Json::object());
        } else {
            otherThread("T");
            terminal("different", "failed");
            test.expect(requests.size() == count && events.status().state == "deferred", "foreign outcomes cannot free A's event slot");
            events.suspend();
            events.resume();
            discoverOn("beta");
            count = requests.size();
            reply(sample("B after resume"));
            test.expect(requests.size() == count, "suspension cannot release A's outcome");
        }
        events.disable();
        count = requests.size();
        terminal("T", "failed");
        test.expect(requests.size() == count && events.status().failed == prior.failed + 1 &&
                        events.status().uncertain == prior.uncertain && !events.status().active(),
                    policy + " preserves A's outcome without resubmitting discarded work");
    }

    const auto returning = events.status();
    armFixture();
    reply(sample("first A"));
    submitOn("alpha", "A-live");
    events.enable(second, fixture);
    discoverOn("beta");
    reply(sample("discard B"));
    events.enable(binding, fixture);
    discoverOn("alpha");
    count = requests.size();
    reply(sample("second A"));
    activity("idle");
    test.expect(requests.size() == count && events.status().dropped == returning.dropped + 1,
                "returning to A discards only B's held observation");
    terminal("A-live", "interrupted");
    submitOn("alpha", "next-A");
    terminal("next-A", "completed");
    test.expect(events.status().interrupted == returning.interrupted + 1 && events.status().completed == returning.completed + 1 &&
                    events.status().uncertain == returning.uncertain,
                "returning to A preserves ownership of both outcomes");
    events.disable();

    for (bool disconnect : {false, true}) {
        for (bool late : {false, true}) {
            armFixture();
            started("interrupted");
            test.expect(sdk.sendRawJson(interrupt), "ordinary interrupt before provider loss");
            if (!late) {
                respond(interrupt.at("id"), Json::object());
            }
            events.suspend();
            if (disconnect) {
                sdk.transportDisconnected("test");
                sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 18));
            }
            sdk.receive(protocol::providerEvent("ready", sdk.providerGeneration() + 1, 19));
            if (late) {
                respond(interrupt.at("id"), Json::object());
            }
            test.expect(!events.status().active(), "provider replacement never restores the old grant");
            armFixture();
            reply(sample("new provider"));
            submitOn("alpha", "new-lifetime");
            terminal("new-lifetime", "completed");
            events.disable();
        }
    }

    for (bool disconnect : {false, true}) {
        const auto prior = events.status();
        armFixture();
        reply(sample("T"));
        submitOn("alpha", "T");
        events.enable(second, fixture);
        discoverOn("beta");
        reply(sample("deferred"));
        test.expect(events.status().state == "deferred", "one outstanding event before losing the provider");
        events.suspend();
        if (disconnect) {
            sdk.transportDisconnected("provider unavailable");
            sdk.receive(protocol::connectionEvent("opened", "me", protocol::Role::Controller, 21));
        }
        sdk.receive(protocol::providerEvent("ready", disconnect ? 1 : 9, 22));
        count = requests.size();
        terminal("T", "completed");
        test.expect(events.status().uncertain == prior.uncertain + 1 && events.status().completed == prior.completed &&
                        !events.status().active() && requests.size() == count,
                    "provider loss retires the unresolved event exactly once without retry");
        armFixture();
        reply(sample("fresh grant"));
        submitOn("alpha", "fresh");
        terminal("fresh", "completed");
        events.disable();
    }

    // Ordinary requests are admitted by the controller even between observation grants.
    for (bool raw : {false, true}) {
        for (bool known : {false, true}) {
            for (const std::string order : {"early", "late", "terminal-first", "settled", "synchronous", "refused", "replaced"}) {
                const auto scenario = order + (known ? " known" : " unseen") + (raw ? " raw" : " typed") + " during suspension";
                armFixture();
                if (known) {
                    started("interrupted");
                }
                events.suspend();
                reply(sample("withdrawn"));
                if (order == "settled") {
                    terminal("interrupted", "completed");
                }
                otherThread("interrupted");
                sdk.setSender([&](const Json& envelope) {
                    if (order == "synchronous") {
                        terminal("interrupted", "completed");
                    }
                    return order != "refused" && send(envelope);
                });
                Json id = interrupt.at("id");
                int callbacks = 0;
                if (raw) {
                    test.expect(sdk.sendRawJson(interrupt) == (order != "refused"), scenario + " transport result");
                } else {
                    id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), [&](auto& response) {
                        ++callbacks;
                        test.expect(static_cast<bool>(response) == (order != "refused" && order != "replaced"),
                                    scenario + " caller result");
                    });
                }
                sdk.setSender(send);
                count = requests.size();
                if (order == "early") {
                    respond(id, Json::object());
                } else if (order == "terminal-first") {
                    terminal("interrupted", "interrupted");
                } else if (order == "replaced") {
                    sdk.receive(protocol::providerEvent("ready", sdk.providerGeneration() + 1, 23));
                }
                test.expect(!events.status().active() && requests.size() == count, scenario + " cannot authorize reception");
                events.resume();
                discoverOn("alpha");
                if (order != "early" && order != "refused") {
                    respond(id, Json::object());
                }
                test.expect(callbacks == (raw ? 0 : 1), scenario + " completes once");
                count = requests.size();
                activity("idle");
                otherThread("interrupted");
                reply(sample("after suspension"));
                const bool live = order == "early" || order == "late" || (order == "refused" && known);
                if (live) {
                    test.expect(requests.size() == count && events.status().reason == (order == "refused" ? "active turn" : "cancelling"),
                                scenario + " waits for the matching terminal");
                    if (requests.size() == count) {
                        terminal("interrupted", "interrupted");
                    }
                }
                test.expect(requests.size() == count + 1, scenario + " permits exactly one eligibility check");
                if (requests.size() > count) {
                    submitOn("alpha", "after-suspension");
                    terminal("after-suspension", "completed");
                }
                events.disable();
            }
        }
    }

    // The controller can operate on alpha while observations are bound to beta.
    for (bool raw : {false, true}) {
        for (const std::string order : {"settled", "unseen", "handoff", "pending", "refused", "live", "closed", "archived", "provider"}) {
            const auto scenario = order + (raw ? " raw" : " typed") + " outside the selected conversation";
            events.enable(second, fixture);
            discoverOn("beta");
            const auto wait = requests.back().at("id");
            if (order != "unseen") {
                acknowledge(ordinaryStart(), "interrupted");
            }
            if (order != "handoff" && order != "pending") {
                terminal("interrupted", "completed");
            }
            activity("idle");
            otherThread("interrupted");
            otherThread("different");
            if (order == "closed" || order == "archived") {
                notification("thread/" + order, {});
            } else if (order == "provider") {
                sdk.receive(protocol::providerEvent("ready", sdk.providerGeneration() + 1, 25));
            } else if (order == "live") {
                acknowledge(ordinaryStart(), "interrupted");
            }
            sdk.setSender([&](const Json& envelope) {
                if (order == "handoff") {
                    terminal("interrupted", "interrupted");
                }
                return order != "refused" && send(envelope);
            });
            Json id = interrupt.at("id");
            if (raw) {
                test.expect(sdk.sendRawJson(interrupt) == (order != "refused"), scenario + " admission");
            } else {
                id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), {});
            }
            sdk.setSender(send);
            if (order == "pending") {
                terminal("interrupted", "completed");
                terminal("later", "completed");
            }
            events.enable(binding, fixture);
            respond(wait, sample("withdrawn"));
            discoverOn("alpha");
            if (order != "refused") {
                respond(id, Json::object());
            }
            count = requests.size();
            activity("idle");
            reply(sample("after replacement"));
            if (order == "live" || order == "closed" || order == "archived" || order == "provider") {
                test.expect(requests.size() == count && events.status().reason == "cancelling", scenario + " protects new work");
                terminal("interrupted", "interrupted");
            }
            test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                        scenario + " needs no duplicate terminal");
            if (requests.size() > count) {
                submitOn("alpha", "after-replacement");
                terminal("after-replacement", "completed");
            }
            events.disable();
            notification("thread/closed", {});
        }
    }

    // Closing a conversation retires coordination, not completion of its already admitted requests.
    for (const std::string close : {"thread/closed", "thread/archived"}) {
        for (const std::string operation : {"start", "raw interrupt", "typed interrupt"}) {
            for (const std::string order : {"before", "after", "resumed", "pending"}) {
                const auto scenario = operation + " acknowledgement " + order + " " + close;
                armFixture();
                const auto wait = requests.back().at("id");
                started("interrupted");
                Json id;
                int callbacks = 0;
                const auto completed = [&](auto& response) {
                    ++callbacks;
                    test.expect(static_cast<bool>(response), scenario + " preserves the actual response");
                };
                if (operation == "start") {
                    id = sdk.turnStart(codex::generated::v2::TurnStartParams(ordinary.at("params")), completed);
                } else if (operation == "typed interrupt") {
                    id = sdk.turnInterrupt(codex::generated::v2::TurnInterruptParams(interrupt.at("params")), completed);
                } else {
                    test.expect(sdk.sendRawJson(interrupt), scenario + " admitted");
                    id = interrupt.at("id");
                }
                const auto complete = [&] {
                    if (operation == "start") {
                        acknowledge(id, "interrupted");
                    } else {
                        respond(id, Json::object());
                    }
                };
                if (order == "before") {
                    complete();
                }
                notification(close, {});
                notification(close, {});
                respond(wait, sample("withdrawn"));
                if (order == "after") {
                    complete();
                }
                test.expect(!events.status().active(), scenario + " cannot reauthorize a closed conversation");
                if (close == "thread/archived") {
                    notification("thread/unarchived", {});
                }
                events.resume();
                thread("notLoaded");
                test.expect(requests.back().at("method") == "thread/resume", scenario + " resumes the exact thread");
                thread("idle");
                reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
                if (order == "resumed") {
                    complete();
                }
                count = requests.size();
                reply(sample("fresh"));
                test.expect(requests.size() == count + 1 && requests.back().at("method") == "thread/read",
                            scenario + " allows progress without a synthetic terminal");
                if (order == "pending") {
                    if (operation == "raw interrupt") {
                        test.expect(!sdk.sendRawJson(interrupt), scenario + " retains the pending request ID");
                    }
                    complete();
                }
                test.expect(callbacks == (operation == "raw interrupt" ? 0 : 1), scenario + " typed completion exactly once");
                if (requests.size() > count) {
                    submitOn("alpha", "after-close");
                    terminal("after-close", "completed");
                }
                events.disable();
                notification(close, {});
            }
        }
    }

    armFixture();
    const auto retiredWait = requests.back().at("id");
    const auto retiredStart = ordinaryStart();
    test.expect(sdk.sendRawJson(interrupt), "start and interrupt overlap at retirement");
    auto foreign = ordinary;
    foreign["params"]["threadId"] = "beta";
    test.expect(sdk.sendRawJson(foreign), "another conversation has its own pending start");
    notification("thread/closed", {});
    respond(retiredWait, sample("retired"));
    events.resume();
    discoverOn("alpha");
    const auto newWait = requests.back().at("id");
    const auto newStart = ordinaryStart();
    acknowledge(retiredStart, "old");
    respond(interrupt.at("id"), Json::object());
    count = requests.size();
    respond(newWait, sample("resumed"));
    activity("idle");
    test.expect(requests.size() == count, "retired responses cannot release a newer pending start");
    terminal("new", "completed");
    acknowledge(newStart, "new");
    test.expect(requests.size() == count + 1, "only new work coordinates the resumed conversation");
    if (requests.size() > count) {
        submitOn("alpha", "fresh");
        terminal("fresh", "completed");
    }
    events.disable();
    notification("thread/closed", {});
    events.enable(second, fixture);
    discoverOn("beta");
    acknowledge(foreign.at("id"), "old");
    count = requests.size();
    reply(sample("independent"));
    test.expect(requests.size() == count, "retirement leaves the other conversation's work intact");
    otherThread("old");
    submitOn("beta", "independent");
    otherThread("independent");
    events.disable();

    for (bool replaceProvider : {false, true}) {
        armFixture();
        const auto oldWait = requests.back().at("id");
        int completions = 0;
        const auto request = sdk.turnStart(codex::generated::v2::TurnStartParams(ordinary.at("params")), [&](auto& response) {
            ++completions;
            test.expect(response.jsonRpcErrorCode() == (replaceProvider ? -32002 : -32001), "caller receives the actual retirement error");
        });
        notification("thread/closed", {});
        respond(oldWait, sample("withdrawn"));
        if (replaceProvider) {
            sdk.receive(protocol::providerEvent("ready", sdk.providerGeneration() + 1, 24));
        }
        events.resume();
        discoverOn("alpha");
        const auto wait = requests.back().at("id");
        sdk.receive({{"kind", "appserver"}, {"payload", protocol::jsonRpcError(request, -32001, "refused")}});
        acknowledge(request, "duplicate");
        test.expect(completions == 1 && events.status().active(), "late error and duplicate cannot affect a resumed grant");
        respond(wait, sample("still authorized"));
        submitOn("alpha", "new work");
        terminal("new work", "completed");
        events.disable();
    }

    for (bool early : {false, true}) {
        const auto before = events.status();
        armFixture();
        reply(sample("event"));
        resolveOn("alpha");
        const auto event = requests.back().at("id");
        notification("thread/closed", {});
        if (early) {
            terminal("event", "failed");
        }
        acknowledge(event, "event");
        test.expect(!events.status().active() && events.status().failed == before.failed + early,
                    "closure does not invent an event outcome or restore a grant");
        terminal("event", "failed");
        test.expect(events.status().failed == before.failed + 1 && events.status().uncertain == before.uncertain,
                    "retired conversation keeps its independently correlated outcome exactly once");
    }

    const auto classifySample = fixture.classify;
    std::vector<int> checks;
    fixture.prepare = [&, n = 0](bool, Source::Call, Source::Ready done) mutable {
        checks.push_back(++n);
        done({});
    };
    fixture.classify = [](const Json& result) noexcept {
        return Source::Result{nullptr, result.contains("timeout")};
    };
    armFixture();
    reply({{"structuredContent", {{"timeout", true}}}});
    events.suspend();
    events.resume();
    reply({{"structuredContent", {{"timeout", true}}}});
    thread("idle");
    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
    test.expect(checks == std::vector<int>{1, 2, 3}, "source preparation retains its callable through timeout and resume");
    events.disable();
    reply({{"structuredContent", {{"timeout", true}}}});

    fixture.prepare = [&](bool, Source::Call, Source::Ready done) {
        events.enable(binding, source.reception());
        done("obsolete preparation");
    };
    events.enable(binding, fixture);
    thread("idle");
    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
    test.expect(events.status().state == "checking" && requests.back().at("method") == "thread/read",
                "a retired source cannot refuse a replacement during synchronous preparation");
    events.disable();
    thread("idle");

    for (bool replace : {true, false}) {
        for (bool asynchronous : {false, true}) {
            for (bool malformed : {true, false}) {
                const auto before = events.status().refused;
                fixture.prepare = [&](bool, Source::Call call, Source::Ready) {
                    const auto fail = [&](const Json& result) {
                        if (replace) {
                            events.enable(binding, source.reception());
                        }
                        if (malformed) {
                            static_cast<void>(result.at("missing"));
                        } else {
                            throw std::runtime_error("preparation could not interpret response");
                        }
                    };
                    if (asynchronous) {
                        call("check", Json::object(), fail);
                    } else {
                        fail(Json::object());
                    }
                };
                events.enable(binding, fixture);
                thread("idle");
                reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
                if (asynchronous) {
                    test.expect(requests.back().at("params").at("tool") == "check", "source issued its preparation request");
                    reply({{"structuredContent", Json::object()}});
                }
                if (replace) {
                    test.expect(events.status().state == "checking" && events.status().refused == before,
                                "retired exception cannot charge or disarm a replacement");
                    thread("idle");
                    test.expect(requests.back().at("method") == "mcpServerStatus/list", "replacement proceeds with its own discovery");
                    events.disable();
                    if (requests.back().at("method") == "mcpServerStatus/list") {
                        reply(Json::object());
                    }
                } else {
                    test.expect(events.status().state == "suspended" && events.status().refused == before + 1 &&
                                    events.status().reason == "invalid observation response",
                                "current preparation failure remains observable once");
                    events.disable();
                }
            }
        }
    }

    fixture.prepare = {};
    fixture.classify = classifySample;
    binding.policy = "context";
    binding.maxAgeMs = 1000;
    events.enable(binding, source.reception());
    ready();
    notification("turn/started", {{"turn", {{"id", "busy"}}}});
    auto nearExpiry = message("expiring");
    nearExpiry["structuredContent"]["message"]["receivedMs"] =
        nearExpiry["structuredContent"]["message"]["receivedMs"].get<std::int64_t>() - 950;
    reply(nearExpiry);
    const auto dropped = events.status().dropped;
    notification("turn/completed", {{"turn", {{"id", "busy"}, {"status", "completed"}}}});
    const auto prepareAfterCooldown = [&](bool replace) {
        binding.policy = "display";
        fixture.prepare = [&, replace](bool initial, Source::Call, Source::Ready done) {
            if (initial) {
                done({});
            } else {
                if (replace) {
                    events.enable(binding, source.reception());
                    core::SNodeC::stop();
                }
                throw std::runtime_error("cooldown preparation failed");
            }
        };
        armFixture();
        reply(sample("cooldown"));
    };
    const auto beforeCooldown = events.status().refused;
    [[maybe_unused]] auto reconcile = core::timer::Timer::singleshotTimer(
        [&] {
            thread("idle");
            test.expect(events.status().dropped == dropped + 1 && events.status().state == "cooldown",
                        "expiry during thread read re-arms without submitting");
            events.disable();

            binding.policy = "turn";
            binding.intervalMs = 100;
            armFixture();
            reply(sample("early-success"));
            thread("idle");
            started("settled");
            terminal("settled", "completed");
            reply({{"turn", {{"id", "settled"}}}});
            events.onChange([&](const auto& status, const auto*) {
                if (status.state == "receiving") {
                    events.onChange({});
                    reply(sample("next"));
                    test.expect(requests.back().at("method") == "thread/read",
                                "next observation reaches eligibility without a second terminal");
                    events.disable();
                    thread("idle");
                    prepareAfterCooldown(false);
                    events.onChange([&](const auto& current, const auto*) {
                        if (current.state == "suspended") {
                            events.onChange({});
                            test.expect(current.reason == "invalid observation response" && current.refused == beforeCooldown + 1,
                                        "a current preparation failure after cooldown is reported once");
                            prepareAfterCooldown(true);
                        }
                    });
                }
            });
        },
        0.15);
    [[maybe_unused]] auto deadline = core::timer::Timer::singleshotTimer(
        [&] {
            test.expect(false, "terminal-first event must rearm reception");
            core::SNodeC::stop();
        },
        3.0);
    core::SNodeC::start(utils::Timeval(1.0));
    test.expect(events.status().state == "checking" && events.status().refused == beforeCooldown + 1 &&
                    requests.back().at("method") == "thread/read",
                "a retired preparation exception after cooldown leaves the replacement in control");
    return test.result();
}
