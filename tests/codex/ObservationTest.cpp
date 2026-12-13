/* SPDX-License-Identifier: LGPL-3.0-or-later OR MIT */
#include "TestHarness.h"
#include "ai/openai/codex/frontend/CodexBridge.h"
#include "ai/openai/codex/frontend/MqttSource.h"
#include "core/SNodeC.h"

#include <chrono>
#include <string>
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
    fixture.decode = [](const Json& sample, Observation& observation) {
        observation.id = sample.at("key");
        observation.receivedMs = sample.at("time");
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
            reply(packet);
            if (policy == "display" || size <= 8192) {
                test.expect(events.status().accepted == admitted + 1, "complete document admitted at applicable boundary");
            } else {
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
    test.expect(sent && !events.status().active(), "presentation failure cannot suppress release");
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

    armFixture();
    reply(sample("deferred elsewhere"));
    thread("active");
    count = requests.size();
    auto foreign = interrupt;
    foreign["params"]["threadId"] = "beta";
    writable = false;
    test.expect(!sdk.sendRawJson(foreign), "unrelated transport refuses");
    writable = true;
    test.expect(events.status().state == "deferred" && requests.size() == count, "unrelated refusal cannot reconsider deferred data");
    activity("idle");
    finishRead(count, "unrelated refusal");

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
    test.expect(sdk.sendRawJson(interrupt), "grant replaced during accepted handoff");
    respond(321, Json::object());
    respond(oldWait, sample("withdrawn"));
    thread("idle");
    reply({{"data", {{{"name", "fixture"}, {"tools", {{"next", Json::object()}}}}}}});
    count = requests.size();
    reply(sample("replacement"));
    finishRead(count, "an older interrupt cannot mark a replacement as cancelling");
    sdk.setSender(send);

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
