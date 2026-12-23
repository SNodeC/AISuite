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

`ai::model::Content` now includes `ai::model::Document`. Update exhaustive visitors to handle external source material separately from a tool result paired with a model call. An unchanged variant size on a given compiler provides no ABI guarantee.

## External observations

AISuite 4 replaces the pull API with a push interface on [Observations](../../src/ai/openai/codex/frontend/Observations.h). Rebuild against `find_package(AISuite 4.0.0 CONFIG REQUIRED)` and link `AISuite::OpenAICodex`. The application owns the input connection, source permissions, filtering and serialization. Remove `McpSource`, `MqttSource`, controller event options and `codex-mqtt-run` from existing deployments. Use MQTTMCP agent mode for MQTT inputs.

A frontend has one conversation binding. Register the source IDs and their external document labels from trusted configuration. Once the bridge has granted control and its provider is ready, enable the binding on the event loop.

```cpp
auto& observations = bridge.observations();
ai::agent::ObservationBinding binding{.conversation = threadId, .policy = "context", .capacity = 4};
observations.enable(binding, {{7, {"telemetry", "greenhouse"}}, {8, {"telemetry", "pump"}}});
```

Wait for `observations.status().state == "ready"`. At local receipt, capture Unix milliseconds for reporting and `ai::agent::ObservationClock::now()` for expiry. Submit an owned UTF-8 document with the selected source and a local sequence.

```cpp
const auto admission = observations.submit({7, sequence, receivedMs, received, std::move(document)});
```

`Admission::Accepted` takes a slot or appends to the queue. `Replaced` accepts the new offer and displaces the oldest pending offer. `Displaced` drops the incoming offer at zero capacity. `Rejected` includes unavailable bindings, unknown sources, future monotonic timestamps, stale offers and size violations. Admission never calls the receiver or sends a bridge request. One deferred drain per binding coalesces changes. The `onChange` receiver gets a status snapshot and, for local display only, a document pointer valid for that call. A missing or throwing display receiver discards that offer.

| Setting | Default | Range and meaning |
|---|---|---|
| `capacity` | 1 | 0–1024 pending offers across all sources, plus one reserved dispatch slot |
| `maxAgeMs` | 60000 | 1000–86400000 from monotonic receipt, exclusive at the deadline |
| `intervalMs` | 1000 | 100–3600000 between submissions |
| `maxBytes` | 8192 | 256–65536 bytes after serialization, capped at 8192 for context and turn |
| `policy` | display | Local display, context insertion or turn start |

`context` uses `thread/inject_items`. `turn` uses `turn/start` with empty input and a labelled `toolOutput`. Both carry an external function output without a call ID. The label is captured at admission. Use `addSource` and `removeSource` to change permissions without rebinding. Removing a source discards its queued and reserved unsent items. A confirmed turn runs to its own conclusion. Source documents are untrusted data. Keep procedures in developer instructions on new thread creation and enforce action permissions at each tool.

While busy, work waits within the capacity bound. A newly busy conversation can return a reservation to the front of the queue if space remains. The SDK checks age again after the fresh thread read. Suspension discards unsent work. Neither disabling nor disconnecting replays ambiguous submissions. Status counters are cumulative over the SDK lifetime, including late settlements from retired generations. `generation` identifies the current binding. `offered` equals rejected, displaced, expired, discarded, displayed, inserted, started, refused and uncertain outcomes plus queued and in-flight work. `started` equals completed, failed, interrupted, unresolved and running turns. Uncertain creation is a separate condition. Reconcile the thread ID before resuming.

### Unattended operation

Use [AutonomousController](../../src/ai/openai/codex/frontend/AutonomousController.h) with the existing frontend `client::ClientConnection`. Configure the binding, instructions and optional writable readiness descriptor before connecting. Register labels through `controller.bridge().observations().addSource(...)`. Select an existing conversation ID or `new` with an absolute workspace. Only creation takes developer instructions. The controller claims a vacant grant, verifies or resumes the conversation and refuses every server request, including unregistered methods. `failedRefusals()` counts failures to send that refusal. Call `notifyReady()` from the deferred change handler once `ready()` becomes true to signal the supervisor.

Use a nonempty UTF-8 namespace and name. The owner can inspect a newly reported workspace in the change callback and retire an unsafe grant before resume or admission. A readiness descriptor must be an inherited writable pipe, FIFO or socket numbered 3 or higher. Passing it transfers ownership.

`ObservationStatus::recoverable()` is derived from the binding lifecycle. Explicit disablement, owner suspension, unresolved creation and permanent refusal outrank recoverable authority loss. Only an explicit resume lifts owner suspension. A new check of an established ID is safe after authority returns. `uncertainOperations` includes ambiguous checks and creation as well as uncertain submissions. Only the latter enter `uncertain` in the offer identity. Controller transfer, closure and archival retire permission to send. Settlement still belongs to the submitted operation. A confirmed turn stays correlated to its provider generation, conversation and turn until the terminal or provider loss.

Controller, provider or frontend loss suspends the binding. Restoring authority checks the same conversation again. Permanent refusal and uncertain creation require operator reconciliation. Applications own transport reconnect and should call `stop()` before shutting down the frontend. A separate interactive controller needs its own bridge or deliberate handover. Keep credentials and runtime data outside the workspace.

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
