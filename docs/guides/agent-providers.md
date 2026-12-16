<a id="banner"></a>

<!-- snodec:begin page-header -->
<a id="banner"></a><a id="page-overview"></a>
<p><picture><source media="(max-width: 640px)" srcset="../media/nav/banner-guides-compact.svg"><img src="../media/nav/banner-guides.svg" alt="AISuite — Guides" width="100%"></picture></p>
<p><a href="README.md#banner" title="Up to Guides"><picture><source media="(prefers-color-scheme: dark)" srcset="../media/nav/up-guides-dark.svg"><img src="../media/nav/up-guides-light.svg" alt="Up to Guides" title="Up to Guides" width="160" height="28"></picture></a><a href="https://github.com/VolkerChristian#banner" title="Volker Christian account"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/account-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/account-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/account-dark.svg"><img align="right" src="../media/nav/account-light.svg" alt="Volker Christian account" title="Volker Christian account"></picture></a><a href="https://github.com/SNodeC#banner" title="SNode.C organization"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/organization-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/organization-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/organization-dark.svg"><img align="right" src="../media/nav/organization-light.svg" alt="SNode.C organization" title="SNode.C organization"></picture></a><a href="../../README.md#banner" title="AISuite repository"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="../media/nav/repository-icon-dark.svg"><source media="(max-width: 640px)" srcset="../media/nav/repository-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="../media/nav/repository-dark.svg"><img align="right" src="../media/nav/repository-light.svg" alt="AISuite repository" title="AISuite repository"></picture></a><br clear="all"></p>
<!-- snodec:end page-header -->

# Agent runtimes and model providers

## Architectural invariant

The agent owns conversations, tools, approvals and persistence. A model provider owns inference and provider credentials. Neither is the other's identity or data model. In particular, Codex still owns every thread and turn; AISuite does **not** maintain a competing conversation cache, replay database, or tool executor.

The existing bridge separates agent and model-provider responsibilities:

```text
CodexUI / frontend SDK -> AISuite bridge -> owned Codex app-server
                                            |                |
                                      direct OpenAI    local Responses service
                                                             |
                                                  ai::model::Provider
                                                             |
                                                  native Anthropic Messages
```

The existing `ai::openai::codex` namespace and `AISuite::OpenAICodex` target are kept for source compatibility. Its pre-existing `provider/` directory means **app-server transport**, not model provider. No upstream Codex changes are used.

## Components and ownership

- `AISuite::Agent`: `ai::agent::Selection` separates agent/provider/model; `Runtime` is the nonblocking lifecycle contract used by the bridge application. `Agent` is the common conversation/start-turn/interrupt/event facade.
- `frontend::CodexAgent` implements that facade using the existing frontend `CodexBridge`. Events normalize text, tool activity and turn completion. Backend-specific approval, history, resume and controller APIs remain available through `backend()`. It stores no conversation state. The facade exclusively owns its normalized notification handlers; do not replace those handlers through `backend()` while using the facade.
- `AISuite::Model`: neutral request, messages, content, tools, tool results, reasoning continuation, streaming events, usage, stop reasons, errors and RAII cancellation. JSON is used for **tool input/schema**, not Responses wire items. Provider registration (`ProviderInfo`) is AISuite-owned.
- `AISuite::Anthropic`: native Messages request construction and stream codec. Knows nothing about Codex or Responses. Model IDs are supplied in configuration.
- `AISuite::HttpStreaming`: bounded POST streaming on SNode.C TCP/TLS, with SNode.C HTTP header/chunk/trailer decoders, a bounded fixed-length body reader and a request-scoped SSE decoder. The existing SNode.C high-level client buffers response bodies; its EventSource is a reconnecting GET client, so neither is appropriate for a billable streaming POST. SNode.C's fixed-length decoder owns a pre-sized body buffer and cannot be drained incrementally, so that path uses a bounded remaining-length reader. No new networking dependency or event loop is introduced.
- Codex `model/ResponsesAdapter`: strictly scoped wire translation through the neutral provider interface. Custom/freeform tools use a neutral object schema containing an `input` string; the adapter unwraps it in the outgoing stream.
- Codex `model/ResponsesService`: authenticated loopback-only HTTP service; SNode.C owns listening, request parsing, response chunking and bounded output.
- Codex `model/ProviderProfile`: private temporary model catalog and supported custom-provider launch configuration. Model discovery comes from AISuite's provider registration; Codex `model/list` exposes it to unchanged CodexUI clients.

The application owns HTTP client -> Anthropic provider -> catalog/service -> app-server runtime, with corresponding reverse lifetime teardown. The service binds **before** the child is started. Startup, stdio JSON-RPC, HTTP and SSE all progress independently in SNode.C's event loop. There is no nested event loop, blocking wait for a model response, or synchronous child-to-parent callback.

`Operation::cancel()` is event-loop confined, idempotent, and suppresses later callbacks. Operation destruction cancels too. Consumer disconnect, failed SSE admission, terminal provider events and application stop cancel upstream work. Slow consumers fail closed instead of accumulating an unbounded model stream.

## Rebuilding C++ consumers

Recompile and relink existing SDK consumers with headers and libraries from the same AISuite installation. The public layout of `frontend::CodexBridge` has changed. Its observation handler belongs to that instance and refers back to it. Construct the bridge in place and pass it by reference or hold it through a stable owner. The current type supports neither copying nor moving. A prebuilt client connecting over the bridge protocol does not establish C++ binary compatibility.

`ai::model::Content` now includes `ai::model::Document`. Update exhaustive visitors to handle external source material separately from a tool result paired with a model call. An unchanged variant size on a given compiler provides no ABI guarantee. Custom `McpSource` implementations using the earlier observation API must update their metadata callback as described below.

## External observations

Use one authorized `codex-controller` and one MQTTMCP consumer for an application. The installed `codex-mqtt-run` script starts and supervises the client, the existing bridge and an independently configured HTTP or HTTPS MQTTMCP. The broker runs separately. The bridge owns the configured app-server transport and routes requests, responses, notifications and approvals. It keeps no event binding, conversation cache or turn scheduler. MQTTMCP runs independently of AISuite. The model never has to poll it.

```text
codex-controller (AISuite observation handling)
    ↕ private bridge connection
codex-bridge
    ↕ existing app-server transport
Codex app-server
    ↕ loaded thread's MCP connection
MQTTMCP
    ↕ MQTT
independent broker
```

`codex-manager` and CodexUI remain generic. CodexUI can connect to the bridge as an observer or explicitly take available control for ordinary work. It has no observation binding or automatic reception controls.

The [controller guide](codex-controller.md) covers the private bridge option, CLI migration and instructions for fresh conversations. A selected procedure is separate from the MCP source and its grants.

### Shared contract

[ai/agent/Observation.h](../../src/ai/agent/Observation.h) defines the conversation, disposition and limits in `ObservationBinding`, plus `ObservationStatus` and the borrowed `Observation` with its source identity, reception ID, Unix milliseconds and serialized document. These types need no source configuration or protocol fields.

The controller supplies a separate [MCP reception contract](../../src/ai/openai/codex/frontend/Observations.h). `frontend::McpSource` names the trusted server and operation, provides the arguments and optional preparation, identifies a document or timeout in a structured result and decodes authorized metadata. Preparation uses the supplied call and completion functions only inline or from the callbacks of those calls. Classification borrows the result and must have no side effects. An in-flight operation keeps its original classifier across rebinding. A revoked document is counted without decoding or displaying it.

The frontend serializes the selected document once and checks its complete size before calling `decode(const Json& document, std::string& id, std::int64_t& receivedMs)`. Read the borrowed document, validate it and supply only the reception ID and Unix time in milliseconds. Return an empty string on success or a rejection reason on failure. The frontend owns the server identity and serialized content throughout presentation and disposition. The decoder has no writable access to either field.

The concrete [frontend::MqttSource](../../src/ai/openai/codex/frontend/MqttSource.cpp) supplies the exact topic grant, finite `mqtt_wait`, interest checks, retained opt-in and publication validation. Its document preserves topic, original byte count, QoS, retained and DUP flags, encoding and UTF-8 or canonical base64 payload. IDs belong to one reception process. A repeated payload, MQTT packet ID or DUP bit cannot establish global uniqueness.

The existing [Codex frontend](../../src/ai/openai/codex/frontend/Observations.h) owns one binding per SDK instance on the SNode.C loop. Use the already connected, controller-authorized `frontend::CodexBridge` (also available from `CodexAgent::backend()`). The ordinary facade and notification handlers remain installed. Register `onChange` before enabling. The receiver borrows a status snapshot and the optional accepted observation only during the call. It may replace or unregister itself or change the binding synchronously. A later decision wins. The SDK contains presentation exceptions and retires connection, controller and provider state before reporting a disconnect. Remove the receiver before its captures expire. Use `status()` for structured facts. The CLI adds its own source settings when presenting this status.

```cpp
#include <ai/openai/codex/frontend/CodexBridge.h>
#include <ai/openai/codex/frontend/MqttSource.h>

// Inside the authorized controller, with a connected sdk and an authorizedThreadId
ai::agent::ObservationBinding binding;
binding.conversation = authorizedThreadId;
ai::openai::codex::frontend::MqttSource mqtt{"mqtt", "demo/in"};
binding.policy = "display";
auto& observations = sdk.observations();
observations.enable(binding, mqtt.reception());
```

| Operation | Effect |
| --- | --- |
| `enable(binding, source)` | Explicit grant. Validate the binding, controller, provider generation, conversation and source before receiving. A replacement invalidates the previous grant. |
| `suspend()` | Stop receiving and clear held data while keeping the configuration. Suspending a disabled binding has no effect. |
| `resume()` | Explicitly recheck a suspended binding, including control and the exact conversation. A failed creation needs a fresh decision. |
| `disable()` | Invalidate event authority until an explicit enable. Existing inference and source subscriptions continue. Use a separate interrupt to cancel inference. |
| `status()` | Distinguish disabled, checking, draining an earlier operation, receiving, processing, deferred, cooldown and suspended with a reason. |

A fresh SDK grant can change the source callbacks even if the visible settings match. The SDK drains any earlier operation first. A replacement requesting creation in the same workspace can reuse the pending creation ID. A different workspace requires its own creation. A late result can identify the conversation without enabling reception.

The SDK reads the exact thread ID and checks its status. It reuses a loaded idle or active conversation and resumes an unloaded one only by its ID. It refuses unavailable or mismatched targets. An explicit `new` authorizes one new thread on startup. Set `ObservationBinding::workspace` to an absolute, separate project directory for that creation. The SDK passes it as `thread/start.cwd`. Read and resume by ID never override the existing workspace. A running client remembers the resulting ID for re-enabling. Save that ID in the deployment configuration before restarting the client if the same conversation is required. A fresh empty thread can be readable before it has a resumable rollout. A thread containing only external output can be loaded and readable while absent from `thread/list`.

On the loaded thread the SDK issues `mcpServerStatus/list`, then `mcpServer/tool/call` for `mqtt_status` and `mqtt_subscriptions`. It requests a missing exact interest using `mqtt_subscribe` at explicit authorization. MQTTMCP owns the broker session, acknowledgement, reconnect and inbox. Disarming never unsubscribes. An existing waiter, unavailable broker, withdrawn interest, failed call or invalid response suspends handling. Resolve the cause and explicitly resume. A normal wait timeout rechecks the source and rearms. Source preparation can report a failure or throw during discovery, a response callback or cooldown recovery. Only the originating grant can be suspended by that failure. Keep the MQTTMCP wait limit at least as large as the selected wait and set transport and tool deadlines higher.

| Policy | Authorized behavior |
| --- | --- |
| `display` (default) | Present the accepted observation locally. No conversation mutation. |
| `context` | Submit a named `function_call_output` through `thread/inject_items`. A later model request can include the data. |
| `turn` | Explicitly permit `turn/start` with empty input and a named `toolOutput` when idle. Observe the actual turn ID and terminal notifications. A turn can cost money. |

For MQTTMCP the output namespace is the configured server name and the operation is `mqtt_wait`. Keep trusted processing instructions in the authorized application configuration or conversation. Qualify external outputs separately for each runtime and provider before enabling either conversation policy. Use `display` when support is unknown or absent. Claude Code Channels is a separate harness mechanism.

#### Document integrity

The limit applies to the complete compact UTF-8 JSON document, including source metadata, escaped characters and Base64 expansion. `display` accepts up to the configured size (maximum 65,536 bytes). For `context` and `turn` the Codex frontend also enforces an 8,192-byte ceiling. A larger document is already consumed at the source. It increments `dropped` before presentation, insertion or turn submission. The frontend keeps the original byte count and never trims or reconstructs a document.

Codex 0.162.1 [processes tool outputs in history](https://github.com/openai/codex/blob/rust-v0.162.1/codex-rs/core/src/context_manager/history.rs) using the effective model policy and [truncation allowance](https://github.com/openai/codex/blob/rust-v0.162.1/codex-rs/utils/output-truncation/src/lib.rs). The [AISuite Anthropic profile](../../src/ai/openai/codex/model/ProviderProfile.cpp) requests 10,000 bytes. The review observed intact 12,000-byte samples and truncation markers at 12,001 bytes on the tested paths. A different model catalog, limit override or runtime can change that threshold. AISuite uses the smaller, independently verified admission limit.

The MQTTSuite `tests/mqttmcp_controllers.py` fixture compares each complete document with the publication read back from MQTTMCP. It exercises Codex 0.162.1 with direct Responses (`gpt-5` fixture) and the [AISuite adapter](../codex/responses-profile.md#request-endpoint) through the native Anthropic Messages request. For each path two injected documents and three turn inputs at 8,192 bytes cover multibyte text, escaping and Base64. Three successive requests preserve the ordered history. Both policies reject 8,193 bytes. The endpoints supply synthetic replies. This qualifies request construction before context compaction. It cannot establish indefinite history retention or authenticated inference.

Selecting a conversation policy declares that the operator has qualified that runtime, model, provider and configuration. Repeat the boundary comparison after any change affecting truncation or translation. Set a smaller `--event-max-bytes` for a smaller verified budget. Use `display` if integrity cannot be established.

Ordinary raw and typed submissions and interrupts share the SDK pending requests. Each outstanding operation in the current lifetime of this conversation blocks automatic submission, including across an older idle read or an unrelated terminal notification. Active or cancelling turns defer automatic submission until terminal reconciliation and a fresh thread read. Reception can continue during a turn until a single observation is held. No further consuming wait runs while held. The provider has no atomic idle-only start and can steer an existing turn. Keep a single writer, including outside this bridge. Choose display only if exclusive submission cannot be assured.

The SDK checks conversation activity separately from the observation grant. During resolution and the final eligibility read, a delayed snapshot cannot overwrite newer lifecycle notifications for that conversation. The final check always validates the conversation ID. A superseded `active`, `idle` or `notLoaded` result leaves the observation held under its original expiry. Once pending operations and live work have settled, a fresh `thread/read` must confirm idle before submission. A current unavailable result suspends handling and counts the held observation as dropped.

A grant controls reception and disposition. Suspending, disabling, changing the binding or releasing control withdraws that permission. The same provider may still be running ordinary work. The SDK tracks identified live turns and cancellations by conversation and turn ID. Re-arming a conversation still waits for its outstanding work, even if an idle notification arrives first. Another conversation can proceed independently of those ordinary operations. A matching terminal notification retires the turn even while disarmed. Disconnecting or replacing the provider retires the previous runtime’s pending requests and live turns. None of these transitions grants permission to resume.

An ordinary interrupt can name a turn that began before reception was enabled. The SDK records the target even when the controller issues the interrupt during observation suspension. Once handed off, the request retains its target across grant changes until acknowledgement or matching completion. A terminal notification during handoff clears the target so a late acknowledgement cannot restore cancellation. If a sender replaces the grant synchronously before handoff finishes, only an already identified live target survives that replacement. A local transport refusal retires only that request. The SDK never retries a refused turn automatically.

For an interrupt issued just after completion, the SDK remembers the most recent terminal turn ID alongside the live turns of each open conversation. This starts before the first observation binding and survives suspension, disablement and binding changes. A different conversation cannot displace that evidence. A matching completion prevents a successful interrupt reply from recreating a cancellation hold unless the SDK has identified new live work with that ID.

Each conversation retains one recent ID until closure, archival or provider loss. A different completion on the same conversation replaces that ID. If the controller then interrupts the older turn and receives a successful reply, the SDK cannot distinguish that superseded completion from an unseen outstanding target. It defers automatic submission until a matching terminal notification arrives or the conversation or provider is retired. A held observation can expire during that wait. An interrupt already awaiting acknowledgement keeps its own matching completion even if further turns complete.

On `thread/closed` or `thread/archived`, the SDK removes live turns and the recent terminal ID for that conversation and retires its pending operations from coordination. Request IDs remain reserved until completion. A delayed reply still reaches its caller, but cannot recreate a turn, reapply cancellation or disarm a resumed conversation under the same ID. New starts use separate terminal evidence. Closing a conversation supplies no turn outcome.

Each SDK instance allows one unresolved automatic event turn across all observation bindings. Switching from A to B while A’s outcome is pending preserves A’s identity. B can display observations and can insert context if independently eligible. A new automatic turn waits for A’s outcome, even on B. The held observation retains its original age limit. Once the outcome arrives, a fresh eligibility check must still succeed on the selected conversation. Disabling or changing the binding discards held work without losing the outstanding outcome.

A submission acknowledgement identifies the turn. A matching terminal notification settles it, even if the notification arrived first or the binding has since been disarmed. Overlapping starts on one conversation share pending terminal evidence for one prior turn plus the peak number of simultaneous starts. A duplicate terminal ID occupies one slot. The last pending start releases the evidence. If excess distinct outcomes make an acknowledgement ambiguous, the SDK suspends automatic handling and counts an unmatched event outcome as uncertain. An idle status cannot clear an identified live turn. This ordering was exercised with a controlled protocol peer. It has not been observed with Codex 0.162.1.

### Limits and trust

| `codex-controller` option | Default | Range or constraint |
| --- | --- | --- |
| `--instructions-file` | unset | Read a local UTF-8 Markdown procedure once per fresh conversation |
| `--event-thread` | unset | Exact ID or explicit `new` |
| `--event-workspace` | unset | Required existing absolute directory for `new`. Ignored for an exact ID. |
| `--event-server` | unset | Registered MCP server |
| `--event-topic` | unset | One exact topic, 1–256 bytes, no MQTT wildcards |
| `--event-policy` | `display` | `display`, `context` or `turn` |
| `--event-wait-ms` | 5000 | 250–10000 |
| `--event-interval-ms` | 1000 | 100–3600000 between disposition or rejection and rearming |
| `--event-max-bytes` | 8192 | 256–65536 for display. Context and turn use the smaller of this value and 8192. |
| `--event-max-age-ms` | 60000 | 1000–86400000 including deferral. Keep source and controller clocks synchronized. |
| `--event-retained` | off | Explicit opt-in for retained startup data |

One finite consuming wait is the maximum. While disarmed the MQTTMCP inbox can still accumulate eligible publications up to its own limits. Stale, future-dated, oversize and disallowed retained messages are rejected. Use different input and response topics and narrow independent publication grants. Never give other tools, controllers or model loops competing consuming access to the same inbox. The source check gives a snapshot. It cannot reserve the inbox. A publisher cannot select a thread, alter permissions or authorize commands. Normal approvals still apply. The unattended client reports unsupported server requests and the SDK returns an error. It grants no approvals.

Disable, suspension, controller release or transfer, provider replacement, thread closure and shutdown invalidate in-flight authority. Only the observation implementation allocates `observation:` request IDs. The SDK rejects ordinary requests in this range and reuse of outstanding IDs. It suppresses observation requests and replies in raw diagnostics, including late replies after callback removal. Server requests and responses keep their independent direction. The callback checks its grant generation and the current controller, connection and provider. A new explicit grant waits for earlier correlated work to drain. The app-server cannot reliably recall an admitted consuming request. A revoked result can be lost permanently. Never replay a publication, insertion or turn with uncertain outcome. Keep all bridge peers trusted. Successfully inserted history can be read through ordinary conversation operations.

`client.observations` reports the binding, controller, provider readiness, reason and cumulative local counters. `accepted` counts admission, `dropped` includes discarded held data, `stale` counts consuming replies the SDK discarded after revocation, `uncertain` includes unresolved consumption, submission or turn outcomes and `refused` counts operational refusals. `timeouts`, `deferred`, `inserted` and `started` distinguish wait expiry, held observations and confirmed submissions. The last event turn stays correlated by conversation and turn ID even after disarming or a thread error. Its terminal notification counts once under `completed`, `failed` or `interrupted`. An unknown terminal status or loss of the connection or provider generation with an unresolved event counts as uncertain. Switching conversations alone never incurs that count. Accounting grants no authority to receive or act. Counters do not prove downstream processing. Only display mode emits the authorized publication in CLI output. Protect output files. Ordinary diagnostic commands can expose conversation data.

### Unattended example

Use Linux with Bash 5.1 or later, `flock`, coreutils, `grep`, `curl`, OpenSSL for this example and the matching `mqttmcp`, `mqttcli`, `codex`, `codex-bridge`, `codex-controller` and `codex-mqtt-run` on PATH. The launcher installs alongside the client. Use an existing isolated broker on loopback port 18883, a free loopback port 3337 and a fresh, short private path. Run these commands in Bash from a writable private project directory. Keep tracing off. Use an isolated home and your own authorized provider setup for inference. This example starts in display mode.

```bash
set +x
umask 077
profile="$PWD/mqtt-demo"
workspace="$PWD/observation-project"
mkdir -m 700 "$profile" "$profile/run" "$profile/codex" "$workspace"
openssl rand -hex 32 > "$profile/token"
export MCP_BEARER_TOKEN="$(cat "$profile/token")"
cat > "$profile/codex/config.toml" <<'TOML'
[mcp_servers.mqtt]
url = "http://127.0.0.1:3337/mcp"
bearer_token_env_var = "MCP_BEARER_TOKEN"
tool_timeout_sec = 15
TOML

# SNode.C configuration output exits with status 2. Verify each file.
save_config() {
    local name=$1 file=$2 rc=0
    shift 2
    XDG_RUNTIME_DIR="$profile/run" XDG_CONFIG_HOME="$profile" \
        "$name" -w "$profile/$file" "$@" || rc=$?
    [[ $rc == 2 && -s "$profile/$file" ]]
}
save_config mqttmcp mqttmcp.conf in-mqtt remote --host 127.0.0.1 --port 18883 \
    session --client-id demo-receiver mcp --transport http --token-file "$profile/token" \
    --allow-subscribe demo/in --allow-publish demo/out --resource demo/in \
    mcp-http local --host 127.0.0.1 --port 3337
save_config codex-bridge bridge.conf codex --codex-home "$profile/codex" \
    --app-server-executable "$(command -v codex)" --bridge-first-frontend-controller=false
save_config codex-controller client.conf codex-controller --json --events \
    --event-server mqtt --event-topic demo/in --event-thread new --event-workspace "$workspace" \
    --event-policy display --event-wait-ms 2000 --event-interval-ms 1000
codex-mqtt-run "$profile" http://127.0.0.1:3337/mcp &
supervisor=$!
```

Keep the service profile, its private `run` directory and Codex home outside the conversation workspace. The client resolves symlinks and rejects creation paths equal to, inside or containing the directory of a configured file, the directory of its resolved target, the runtime directory or client-visible `CODEX_HOME` (default `$HOME/.codex`). If the bridge selects another home on its own host, the operator must also keep that directory separate. Failure to resolve a configured file during validation prevents creation. The workspace must exist on the runtime host. This check is not filesystem isolation. It selects a working directory without granting any new filesystem or tool permissions.

Wait for `controller ready` on stderr and the `receiving` report on stdout. Inspect the returned conversation ID. Publish from an independent MQTT client.

```bash
mqttcli --config-file /dev/null in-mqtt --disabled=false remote --host 127.0.0.1 --port 18883 \
    session --client-id demo-source pub --topic demo/in --message sensor-17 socket --reconnect=false
printf 'events status\n' > "$profile/run/commands"
printf 'events suspend\n' > "$profile/run/commands"
printf 'events resume\n' > "$profile/run/commands"
printf 'events disable\n' > "$profile/run/commands"
printf 'threads\n' > "$profile/run/commands"
printf 'events enable\n' > "$profile/run/commands"
```

Use these commands individually and inspect the resulting state. `--events` starts unattended handling and keeps the client running at EOF. Without it the normal prompt, diagnostics and EOF behavior remain. The same `events` commands work interactively with configured binding options. `acquire` and `release` use the bridge's normal controller policy. Only the initial unattended startup requests unowned control. An occupied bridge rejects the attempt.

### Supervision and controller handover

Answer pending app-server requests before releasing or transferring control.
If the bridge refuses the handover, the current controller keeps the requests
and can still respond. An explicit decision to disable observations remains in
effect. Once the outstanding answers are admitted, request the handover again.
An unexpected disconnect causes the bridge to send an error for each unanswered
request. If the provider refuses that error, the bridge retires the provider
connection. Check the new session before acting on an uncertain outcome.

`codex-mqtt-run PROFILE URL|external|stdio [external]` locks the private run directory. The URL must match the configured authenticated HTTP or HTTPS `/mcp` endpoint. It checks for an occupied listener, starts one MQTTMCP and waits for HTTP 401. Use `external` instead of the URL for an existing service or `stdio` when Codex launches MQTTMCP. Both skip standalone startup. The optional final `external` leaves the bridge to its owner and uses the frontend transport in `client.conf`. Otherwise the launcher starts the configured bridge on `PROFILE/run/codex-bridge.sock`. Use the matching client socket. The bridge owns or connects to its app-server. The launcher has no protocol logic.

The client normally signals readiness on the private descriptor after discovery, source checks and local admission of the first wait. Check `events status` for the effective state. An explicit `events disable` or `events suspend` overrides startup even before provider readiness or during conversation resolution or source preparation. In that case readiness means the controller has authority and a ready provider while reception remains disarmed. Use `events enable` after disabling or `events resume` after suspension. Suspending and resuming cannot undo a disable. Repeating `events enable` with this client’s fixed configuration leaves an active grant and its in-flight request intact. A pending creation may still return its exact ID. Disarming never cancels a running inference turn.

Terminal unattended startup failures, including denied control, invalid binding or exhausted transport retries, return a nonzero client exit status. Transport retry settings remain effective. Explicit quit and ordinary interactive EOF remain normal exits. Initial startup failure unwinds owned processes. A failed controller restart leaves owned services available. Service loss ends the deployment. Run the launcher in the foreground for a service supervisor such as systemd with a private environment, a short absolute profile path and a shutdown timeout sufficient for sequential child termination. Avoid restarting uncertain application actions automatically.

1. With the controller running, send `events disable` and then `release` using the FIFO. Check the bridge role. Send `quit` or use `kill -USR1 "$supervisor"` to stop only this client. The stop signal applies during initial readiness and restart as well as steady operation. The launcher keeps the client stopped until an explicit restart. Write to the FIFO only with a running reader.
2. Keep the services running. Use an external bridge profile in `codex-manager` pointing to the existing Unix socket. CodexUI may observe or use **Claim control** for ordinary conversation work after release. It inherits no event authority. Tool-output-only threads can be missing from the browser even when the runtime can read them. CodexUI has no added lookup by ID. Do not invent a user message to force discovery.
3. Release control in CodexUI or close its connection. Let the old consuming request drain. While the client is stopped replace `event-thread="new"` in `client.conf` with the exact quoted ID. Choose `event-policy="context"` or `event-policy="turn"` only if authorized and qualified. Use `kill -USR2 "$supervisor"` and wait for confirmation. A refused restart leaves the other controller in place.

4. Use `kill -TERM "$supervisor"` followed by `wait "$supervisor"` for full shutdown. Only processes started by the launcher are stopped. If both services are external, the launcher exits with the last client. Run it again for a new controller.

### Codex-owned stdio alternative

For a separate deployment with Codex-owned stdio, replace the entire server entry in the dedicated `config.toml` with the following. Substitute the absolute installed executable path. Use the same independent broker as above. Stop any previous deployment of this consumer before starting it here.

```toml
[mcp_servers.mqtt]
command = "/absolute/path/to/mqttmcp"
args = ["--config-file", "/dev/null", "in-mqtt", "remote", "--host", "127.0.0.1", "--port", "18883", "mcp", "--allow-subscribe", "demo/in", "--allow-publish", "demo/out"]
tool_timeout_sec = 15
```

Use `codex-mqtt-run "$profile" stdio` with the same bridge and client configuration. The launcher skips standalone MQTTMCP and the app-server starts the configured subprocess. For ordinary interactive MCP use, a managed profile in `codex-manager` can also use this server entry. Only the authorized CLI controller runs observation handling.

## Configuration

Build with `AISUITE_ENABLE_ANTHROPIC=ON` (default), using an installed SNode.C with HTTP client/server, IPv4 plain/TLS transports, OpenSSL and nlohmann-json. Set it `OFF` to retain the original runtime without the new model HTTP/TLS dependencies.

Supply an API key only through the environment, and a model ID available to your Anthropic account. Do not put credentials in command-line arguments or config files checked into source control:

```sh
# Supply ANTHROPIC_API_KEY through your environment/secret-management workflow.
# Set CLAUDE_MODEL to an available model and ISOLATED_CODEX_HOME to a dedicated directory.
codex-bridge codex --agent codex --model-provider anthropic \
  --model "$CLAUDE_MODEL" --codex-home "$ISOLATED_CODEX_HOME"
```

`codex` is the application's configuration subcommand. Optional settings:

| Option | Default / meaning |
| --- | --- |
| `--agent` | `codex`; only implemented runtime |
| `--model-provider` | `openai`; existing directly configured Codex path |
| `--model` | existing Codex default on direct path; **required** for Anthropic |
| `--anthropic-api-key-env` | `ANTHROPIC_API_KEY` |
| `--anthropic-base-url` | `https://api.anthropic.com`; native API root, not `/v1/messages` |
| `--model-maximum-output-tokens` | `8192`, per inference |
| `--model-context-window` | `200000`; set to the selected model's supported capacity |

The initial application registry contains the configured Anthropic model. Native library callers may register multiple models. There is no hardcoded Claude model identifier, provider model-list HTTP call, or dependency on Codex's OpenAI catalog.

Anthropic selection requires the **owned stdio** app-server transport. Existing external Unix/WebSocket app-server connections remain unchanged for the direct path; AISuite cannot safely reconfigure an independently owned app-server process.

For CodexUI, connect to the same AISuite frontend endpoint as before. Select the configured model from `model/list`, or pass `modelProvider=anthropic` and that model when starting a thread. A thread cannot change to an unregistered model silently. No Anthropic, SSE or compatibility-endpoint details cross the UI boundary. Existing rich C++/TypeScript UI APIs remain supported; migrating UI consumers to the small normalized C++ agent facade is optional, not a broad UI redesign.

Running `codex-bridge` without the new options uses the existing Codex configuration and authentication **directly**, without a compatibility listener or generated catalog. Setting `--model` on this path overrides only the child model. Existing Codex-home, transport, approval and sandbox configuration is not rewritten.

## Authentication and network policy

- The compatibility endpoint binds only IPv4 loopback, with a random 256-bit bearer token given to the owned child via `AISUITE_MODEL_TOKEN`, not command arguments.
- The configured Anthropic key environment variable is cleared in the child's inherited environment. The child receives neither the provider API key nor the Anthropic URL. As with any same-user process, OS process-memory inspection is outside this in-process separation; this is not a separate-UID security boundary.
- Native HTTPS checks both the certificate chain and DNS/IP peer identity **before** sending the API key. Only HTTP to `127.0.0.1:<port>` is accepted for local fixtures. IPv6-literal provider URLs, HTTP proxies and redirects are not implemented.
- Requests/streams are bounded at 64 MiB, SSE events at 1 MiB, HTTP headers at 64 KiB, local concurrent streams at 16 and the local write queue at 8 MiB. Slow consumers are disconnected/cancelled. Native HTTP has 120-second read-idle and 30-second write timeouts; there is no automatic inference retry in AISuite. Codex retains its own retry policy. There is no overall generation deadline.
- Compression and HTTP upgrade are unsupported; requests ask for identity encoding. Secrets and full model prompts are not logged by the new components.

## Anthropic semantics and continuation

System instructions are separate from user/assistant messages. Consecutive same-role messages are merged. All `tool_result` blocks lead the immediately following user message; multiple tool-use IDs and results are preserved and checked. Streamed tool JSON is accumulated and parsed only at content-block completion. Native invalid names (for example namespaced tools) are reversibly aliased per request, with stable names across declaration reordering; collisions fail rather than misroute.

Usage distinguishes uncached input, cache reads, cache writes and output; cumulative `message_delta` counts replace, rather than increment, earlier values. Stop reasons are explicit. Native `message_stop`, not TCP EOF, determines successful completion. API errors, malformed content and truncated streams cannot become success.

Native provider callers may enable **manual-budget thinking** and preserve each complete `Reasoning.continuation` verbatim when replaying assistant content. Signed thinking and redacted blocks are opaque provider-owned state, not OpenAI reasoning. Unsigned, modified or cross-provider state is rejected. Adaptive thinking and model-specific beta features are not implemented.

The Codex compatibility profile deliberately sets thinking **disabled**. It does not invent an encrypted Responses item, drop signed state, or use an in-memory cache to make a resumed Codex thread accidentally work. Select a Claude model that supports this configuration. Reasoning controls/items outside the documented profile fail explicitly. All necessary non-thinking tool state is in Codex's replayed history, including across restarts; no Responses ID lookup is needed.

## Verification and opt-in coding turn

```sh
cmake -S . -B "$BUILD_DIR" -DAISUITE_BUILD_CODEX_TESTS=ON
cmake --build "$BUILD_DIR" --parallel 8
ctest --test-dir "$BUILD_DIR" -L focused --output-on-failure
ctest --test-dir "$BUILD_DIR" -R 'CodexModelCatalogTest|CodexAnthropicCodingTurnMock' --output-on-failure
```

`CodexModelCatalogTest` uses the actual installed Codex app-server over stdio to verify catalog loading, model discovery and Anthropic thread selection without making a model request. It needs no Anthropic credential.

`coding_turn.py` uses the **same Unix frontend contract as CodexUI**, the production bridge application, the configured Codex executable, local Responses service and native Anthropic provider. Its default local native-API fixture requests a real file read, a real custom `apply_patch`, a real unit-test execution and a final answer, checking all inference continuations and the resulting file. This headless boundary test does not claim to launch or visually test CodexUI itself.

To run the billable real Claude variant (key must already be exported):

```sh
export AISUITE_ANTHROPIC_TEST_MODEL="$CLAUDE_MODEL"
python3 tests/model/coding_turn.py \
  --bridge "$BUILD_DIR/src/apps/codex-bridge/codex-bridge" --live
```

Or configure `-DAISUITE_ANTHROPIC_LIVE_TEST=ON` and run `ctest --test-dir "$BUILD_DIR" -R CodexAnthropicCodingTurnLive --output-on-failure`. Missing credentials/model, unavailable Codex or denied socket capability produce an explicit **skip (77)**, never a fake pass. All edits run in a fresh temporary project with isolated `CODEX_HOME`, workspace-write sandbox and never-approval; production sandbox/approval defaults are unchanged. The test checks that Codex used tools, patched the file, streamed its final answer and completed its turn. For manual CodexUI acceptance, use that same isolated project/task against the configured bridge and verify the displayed tool events and final completion.

## Deliberate scope and remaining acceptance

See [the pinned compatibility profile](../codex/responses-profile.md#banner). This is a text/coding-tools slice, not a general Responses server: no images/audio, hosted search, deferred tool loading, stored response IDs, Responses Lite, background requests, compaction endpoint or structured-output constraints. Custom-tool Lark syntax is given as instructions, not enforced by constrained decoding. Codex's actual tool validates input. Mid-conversation system/developer changes after assistant history are rejected rather than silently moved to global instructions.

Detailed build/test outcomes and line accounting: [verification record](../records/anthropic-verification.md#banner).
