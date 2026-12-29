<a id="banner"></a>
<!-- snodec:begin header -->
<a name="project-overview"></a>

<p align="center">
  <picture>
    <source media="(max-width: 600px)" srcset="docs/media/hero-mobile.svg">
  <img src="docs/media/readme-hero.svg" alt="AISuite — Connect applications to coding agents." width="100%">
  </picture>
</p>

<!-- snodec:begin organization -->
<p><a href="https://github.com/VolkerChristian#banner" title="Volker Christian account"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/media/nav/account-icon-dark.svg"><source media="(max-width: 640px)" srcset="docs/media/nav/account-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="docs/media/nav/account-dark.svg"><img align="right" src="docs/media/nav/account-light.svg" alt="Volker Christian account" title="Volker Christian account"></picture></a><a href="https://github.com/SNodeC#banner" title="SNode.C organization"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/media/nav/organization-icon-dark.svg"><source media="(max-width: 640px)" srcset="docs/media/nav/organization-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="docs/media/nav/organization-dark.svg"><img align="right" src="docs/media/nav/organization-light.svg" alt="SNode.C organization" title="SNode.C organization"></picture></a><a href="#banner" title="AISuite repository"><picture><source media="(max-width: 640px) and (prefers-color-scheme: dark)" srcset="docs/media/nav/repository-icon-dark.svg"><source media="(max-width: 640px)" srcset="docs/media/nav/repository-icon-light.svg"><source media="(prefers-color-scheme: dark)" srcset="docs/media/nav/repository-dark.svg"><img align="right" src="docs/media/nav/repository-light.svg" alt="AISuite repository" title="AISuite repository"></picture></a><br clear="all"></p>
<!-- snodec:end organization -->

# AISuite

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/media/snodec-chip-dark.svg">
  <img src="docs/media/snodec-chip-light.svg" alt="Suites · Product" width="240" height="32">
</picture>
<!-- snodec:end header -->

<!-- snodec:begin status -->
[![License: MIT or LGPL 3.0 or later](https://img.shields.io/badge/License-MIT%20OR%20LGPL--3.0--or--later-334155?style=flat)](LICENSE)
<!-- snodec:end status -->

**Agent integration, built for event-driven applications.** AISuite provides asynchronous C++ libraries, a multi-client Codex bridge and a framework-neutral TypeScript frontend SDK, built on [SNode.C](https://github.com/SNodeC/snode.c#banner).

Connect native applications, browser frontends and custom clients to a Codex app-server. Keep transport and routing in AISuite; keep conversations, tools, approvals and persistent history with the agent runtime.

<!-- snodec:begin menu -->
<p>
  <a href="#quick-start" title="Start"><img src="docs/media/menu/start.svg" alt="Start" width="160" height="28"></a>
  <a href="#install" title="Install"><img src="docs/media/menu/install.svg" alt="Install" width="160" height="28"></a>
  <a href="docs/guides/build-from-source.md#banner" title="Build"><img src="docs/media/menu/build.svg" alt="Build" width="160" height="28"></a>
  <a href="#first-success" title="Use"><img src="docs/media/menu/use.svg" alt="Use" width="160" height="28"></a>
  <a href="#configuration" title="Configure"><img src="docs/media/menu/configure.svg" alt="Configure" width="160" height="28"></a>
  <a href="#architecture" title="Architecture"><img src="docs/media/menu/architecture.svg" alt="Architecture" width="160" height="28"></a>
  <a href="#contributing" title="Contribute"><img src="docs/media/menu/contribute.svg" alt="Contribute" width="160" height="28"></a>
</p>

<!-- snodec:end menu -->

## Quick start

1. [Install](#install): get AISuite and its required dependencies.
2. [Use](#first-success): connect the bridge to a configured Codex app-server.
3. [Configure](#configuration): review runtime settings and access controls before deployment.

## First success

[Install AISuite](#install), then [run the bridge](#run-the-bridge) with a configured Codex app-server. For application code, continue to the [C++ and TypeScript integration examples](#integrate).

### Run the bridge

**You need:** AISuite installed with its applications, a configured Codex executable available to the same operating-system user, and two terminals. The generated protocol and Anthropic compatibility profile target Codex **0.162.1**; a different version needs compatibility checks, not an assumption of support. See the [pinned profile](docs/codex/responses-profile.md#banner).

**Terminal 1:** start the bridge:

```sh
codex-bridge --config-file /dev/null
```

The default configuration uses the owned stdio app-server and a private Unix frontend socket: a valid, private `XDG_RUNTIME_DIR` plus `/codex-bridge.sock`, otherwise `/tmp/codex-bridge-<uid>/codex-bridge.sock`. Network listeners are disabled until explicitly enabled.

**Terminal 2:** select the Unix client, using the same user and runtime environment as the bridge:

```sh
codex-controller --config-file /dev/null \
  codex-controller-unix --disabled=false
```

The bridge and interactive client use the same private runtime socket default when launched by the same user with the same environment. Once connected and the provider is ready, enter `threads`; use `help` to inspect commands and `quit` to exit.

**Expected result:** `connected using Unix JSONL`, followed by a `thread/list` JSON response after `threads`. An empty thread list is a valid result. This verifies transport, bridge routing and app-server readiness without creating a thread or making a paid model request. Provider-startup or protocol errors are failures, not successful empty responses.

See [Operating codex-controller](docs/guides/codex-controller.md) for private and shared deployments, config migration, per-conversation Markdown procedures and explicit skills.

#### Run a private bridge over stdio

A parent that speaks the frontend JSONL protocol can launch the bridge in the foreground with two independent stdio connections.

```sh
codex-bridge --config-file /dev/null --daemonize=false \
  codex --app-server-transport stdio \
  codex-bridge --disabled=true \
  codex-bridge-stdio --disabled=false
```

The parent sends frontend envelopes on stdin and reads them from stdout. Keep stderr separate for diagnostics. The bridge starts its own app-server on separate pipes after the frontend attaches. Closing the frontend ends the bridge and its owned app-server. An app-server reached over a Unix or TCP WebSocket remains under its existing owner.

The `codex-bridge-stdio` instance is disabled by default. This example disables the default Unix listener, so independent controllers cannot connect. Use a listening endpoint for handover between independent frontends. Controller and observer permissions apply on every transport.

#### Serve a browser frontend

With WebSocket support built, enable a loopback listener:

```sh
codex-bridge --config-file /dev/null codex-bridge-websocket-ipv4 --disabled=false \
  local --host 127.0.0.1 --port 8080
```

The same listener serves a built CodexWUI at `/` and upgrades `/codex` with the `codex` WebSocket subprotocol. Install the web artifact using [CodexWUI](https://github.com/SNodeC/CodexUI#project-overview). The default static root is the configured install data directory's `codexui/web`; the `codex` configuration subcommand's `--bridge-web-root PATH` option overrides it. If CodexWUI is installed under a different prefix, set `--bridge-web-root PATH` to its actual installed static directory; the prefixes need not match. An empty root disables static delivery without disabling WebSocket. **No Node process is needed to serve the installed application.**

> **Deployment boundary:** controller/observer roles are routing permissions, not user authentication or tenant isolation. Observer reads can include workspace files. Keep listeners private unless you provide an appropriate authenticated access boundary. Review [Configuration](#configuration) before sharing a session.

### Integrate

#### C++ / SNode.C

```cmake
find_package(AISuite CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE AISuite::OpenAICodex)
```

Public Codex headers live under `aisuite/ai/openai/codex`; the namespace is `ai::openai::codex`. Use the frontend proxy for the full Codex protocol or `frontend::CodexAgent` for the common conversation/start-turn/interrupt facade. The underlying Codex APIs remain accessible through `backend()`.

Start with the [interactive client implementation](src/apps/codex-controller) and [SDK architecture reference](docs/architecture/codex-bridge.md#banner).

#### TypeScript / browser

Using the installed frontend SDK package:

```ts
import {
  ClientConnection,
  CodexBridgeClient,
  WebSocketTransport,
} from "@snodec/codex-frontend";

const client = new CodexBridgeClient();
const connection = new ClientConnection(client);
const transport = new WebSocketTransport(connection, "ws://127.0.0.1:8080/codex");

client.onServerNotification("thread/started", notification => {
  console.log(notification.params?.thread);
});
```

The transport negotiates the bridge subprotocol. The application owns connection lifetime and reconnect intent. See the [SDK guide](packages/codex-frontend/README.md#banner) for request APIs and lifecycle details; CodexWUI consumes the installed SDK archive through CMake discovery, independently of the AISuite checkout and build directory. The archive is built and installed from source; this is not an instruction to install a published npm release.

If the first run fails, use [build and runtime troubleshooting](docs/guides/build-from-source.md#troubleshooting).

## Capabilities

### Agent runtime and model provider

**Codex is the implemented agent runtime.** The normal OpenAI route stays direct; AISuite can also adapt an owned Codex app-server to its native Anthropic provider. That path supports the documented text-and-coding-tools profile, not a general Responses implementation or a Claude Code runtime. Images/audio, hosted search and thinking are outside that compatibility path. See the [provider guide](docs/guides/agent-providers.md#banner) and [compatibility profile](docs/codex/responses-profile.md#banner) for configuration and limits.

### What you can build

- **Shared agent workspace:** run `codex-bridge` and connect a controller plus observers to one app-server session.
- **Native integration:** link C++ targets into a SNode.C application and use typed, asynchronous agent or protocol APIs.
- **Browser frontend:** use `@snodec/codex-frontend` over WebSocket without reproducing server-side routing.

For ready-made applications, see **[Codex(W)UI](https://github.com/SNodeC/CodexUI#banner)**: **CodexUI** for the native Qt workspace and **CodexWUI** for the browser, both using this bridge.

### Libraries and applications

- `AISuite::OpenAICodex` — Typed backend and frontend SDKs, bridge routing, app-server and client transport adapters.
- `AISuite::Agent` — Common agent selection, conversation/start-turn/interrupt facade and lifecycle contracts.
- `AISuite::Model` — Provider-neutral inference, streaming, usage and cancellation contracts.
- `AISuite::Anthropic` — Native Anthropic Messages API provider; optional at build time.
- `@snodec/codex-frontend` — Framework-neutral TypeScript frontend proxy, connection lifecycle and generated protocol declarations.
- `codex-bridge` — Multi-client bridge application; optional integrated HTTP/WebSocket listener.
- `codex-controller` — Interactive SNode.C frontend. Applications can embed the SDK’s [unattended observation controller](docs/guides/agent-providers.md#external-observations).

#### One schema, two typed frontends

C++ views and TypeScript declarations are generated from the same pinned app-server schema and operation bindings. C++ values provide direct field access plus `getRaw()` for lossless access to the original JSON. Raw JSON-RPC submission remains available alongside typed methods.

Generation checks and cross-language equality tests detect drift. Protocol coverage describes the **selected schema**, not a promise that every server version implements every method or that observers may call every read-like API.

#### Transports that fit the application

The app-server side supports an owned **stdio JSONL** process or an externally managed app-server over **Unix, IPv4 or IPv6 WebSocket**. Frontend transports include stdio, Unix streams, TCP, optional TLS, HTTP/WebSocket and optional RFCOMM, depending on the installed SNode.C components and build options.

All carry the same bridge semantics. Transport selection does not create another agent implementation. See the [transport and lifecycle reference](docs/architecture/codex-bridge.md#banner).

## Architecture

<picture>
  <source media="(max-width: 600px)" srcset="docs/media/architecture-mobile.svg">
  <img src="docs/media/architecture.svg" alt="Native, browser and custom clients connect to AISuite, then Codex app-server. Codex owns agent execution and history; inference uses OpenAI directly or the optional local Anthropic adapter.">
</picture>

Three boundaries keep the integration understandable:

1. **Applications own presentation and interaction.** Frontend SDKs correlate requests and deliver events; they do not retain a second conversation store.
2. **AISuite owns transport and routing.** The bridge translates request IDs, dispatches responses to their owners, broadcasts notifications and enforces controller/observer policy. Frames are bounded. Socket writers use SNode.C’s configurable watermarks; the owned app-server stdin queue retains its hard bound.
3. **Codex owns the agent session.** Threads, turns, tools, approvals and persistence remain upstream. A model provider handles inference, not agent lifecycle.

“Stateless bridge” means **no retained Codex-domain state**—not an absence of connection state, pending requests or routing tables.

## Configuration

The [runtime configuration contract](docs/architecture/codex-bridge.md#configuration) separates the `codex` application section from named SNode.C transport instances. Inspect `codex-bridge codex --help` and the selected listener's `--help=expanded`; use `--write-config FILE` to save and exit, then `--config-file FILE` to load the settings. Protect exported files and logs.

Controller/observer roles are routing permissions, **not authentication or tenant isolation**. Observers may read workspace files and receive broadcasts; disabling observer requests does not redact notifications. Keep Unix sockets private and network listeners on loopback unless an external authenticated access boundary protects them. See [access and control policy](docs/architecture/codex-bridge.md#access-boundary) for the actual flags.

For browser listeners and static assets, see [Serve a browser frontend](#serve-a-browser-frontend). Build-time options belong in [Build from source](docs/guides/build-from-source.md#banner).

## Documentation

Manual CI runs reusable build verification and checks the pinned Codex protocol. See the organization [workflow graph](https://github.com/SNodeC/.github/blob/main/docs/workflow-graph.md#banner) for triggers, shared verification and publication boundaries.

[Documentation index](docs/README.md#banner) — bridge, provider and frontend SDK guides.

| Topic | Reference |
| --- | --- |
| Bridge, SDKs, configuration and transport matrix | [Architecture](docs/architecture/codex-bridge.md#banner) |
| Agent and model-provider separation | [Providers](docs/guides/agent-providers.md#banner) |
| Anthropic through Codex: supported semantics | [Compatibility profile](docs/codex/responses-profile.md#banner) |
| Controller/observer boundaries | [Access boundary](docs/architecture/codex-bridge.md#access-boundary) |
| Browser/Node frontend integration | [TypeScript SDK](packages/codex-frontend/README.md#banner) |
| Native and browser consumers | [Codex(W)UI](https://github.com/SNodeC/CodexUI#banner) — CodexUI and CodexWUI |

When reporting a problem, include AISuite, SNode.C and Codex revisions, the transport, and a minimal reproduction. Remove credentials and private payloads from logs.

## Platforms and packages

The documented native build targets Linux with a C++20 toolchain, CMake 3.18+ and the SNode.C default-branch source installation described in the build guide. See the [build prerequisites](docs/guides/build-from-source.md#prerequisites) for optional transport and provider components.

### Install

Check the [target list](ci/packages.json) and [signed package feeds](https://github.com/SNodeC/Packages#readme) for an available version. On a configured native system use `apt install aisuite` or `dnf install aisuite` for the bridge and controller. Install `aisuite-dev` for headers, static libraries, CMake targets and the frontend npm archive. SDK consumers that connect to an existing bridge can install the development package alone.

Upgrade the selected packages and their matching SNode.C modules together. The complete `snodec` installation remains an independent choice. Rebuild consumers of the static SDK when updating its linked code. See [OpenWrt packaging](ci/openwrt/README.md) for the 24.10 and 25.12 targets, and the [source build guide](docs/guides/build-from-source.md#banner) for custom configurations.

## Releases

Check the [releases page](https://github.com/SNodeC/AISuite/releases) for release notes. The frontend SDK is distributed as an installed npm archive.

## Contributing

[Engineering instructions for coding agents](AGENTS.md).

[Report an issue](https://github.com/SNodeC/AISuite/issues) with the revisions, transport and sanitized reproduction described in [Documentation](#documentation). The [build and verification guide](docs/guides/build-from-source.md#development-checks) covers the existing checks.

<!-- snodec:begin ecosystem -->
## Ecosystem

Depends on [SNode.C](https://github.com/SNodeC/snode.c#banner) · Used by [CodexUI and CodexWUI](https://github.com/SNodeC/CodexUI#banner)
<!-- snodec:end ecosystem -->

<!-- snodec:begin footer -->
Choose either [MIT](LICENSE-MIT) or [LGPL-3.0-or-later](LICENSE-LGPL-3.0-or-later). AISuite is an independent SNode.C-based project, not an official OpenAI or Anthropic SDK.

Maintainer: [Volker Christian](https://github.com/VolkerChristian#banner). [Organization](https://github.com/SNodeC#banner) · [Contributing](#contributing) · [Security](https://github.com/SNodeC/.github/blob/main/SECURITY.md)
<!-- snodec:end footer -->
