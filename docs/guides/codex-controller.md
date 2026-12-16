# Operating codex-controller

The terminal can observe a bridge or act as its controller. Only the current bridge grant permits control. A listening bridge supports independent clients and handover. Private stdio gives a single frontend exclusive use of its child’s pipes. The provider may be a bridge-owned stdio child or an independently managed app-server in either arrangement. Codex separately selects the registered stdio or HTTP(S) MCP server.

## Migrate a saved configuration

Upgrade the command, scripts, native config and discovery consumers together. There are no aliases. Keep a backup of your profile. The configuration reader can silently ignore retired keys. An inspection exit status of 2 alone does not establish that the intended settings took effect.

| Before | Now |
|---|---|
| Program `codex-bridge-client` | `codex-controller` |
| Command section `codex-client`, INI header `[codex-client]` | `codex-controller`, `[codex-controller]` |
| Dotted keys `codex-client.*` | `codex-controller.*` |
| Instance names and dotted prefixes `codex-bridge-client-*` | `codex-controller-*` |
| Default config `$XDG_CONFIG_HOME/snode.c/codex-bridge-client.conf` | `$XDG_CONFIG_HOME/snode.c/codex-controller.conf` |
| Default log `$XDG_STATE_HOME/snode.c/codex-bridge-client.log` | `$XDG_STATE_HOME/snode.c/codex-controller.log` |

Keep all existing suffixes verbatim. Full builds provide `unix`, `ipv4`, `ipv6`, `tls-ipv4`, `tls-ipv6`, `rfcomm`, `rfcomm-tls`, `websocket-ipv4`, `websocket-ipv6`, `wss-ipv4` and `wss-ipv6`. The additional `stdio` instance is disabled by default. Exactly one frontend must be enabled. For example, change `codex-bridge-client-unix.remote.sun-path` to `codex-controller-unix.remote.sun-path` and keep its value. Leave `codex-bridge`, provider instance names, `bridge.connection`, `bridge.controller` and `client.observations` unchanged.

The usual XDG defaults are `~/.config` and `~/.local/state`. Keep explicitly selected paths, including `client.conf` for `codex-mqtt-run` and any deployment-specific `controller.conf`. Update the contents of those files and any wrapper arguments. In Manager, review the saved listening profile’s readiness executable and configuration. If it explicitly names the retired tool, choose the new executable or a compatible custom wrapper. Save no credentials in the profile. A private CodexUI profile has no separate probe.

```sh
codex-controller --help=expanded
codex-controller --config-file ./controller.conf -S
codex-controller --config-file ./controller.conf --write-config ./reviewed.conf
```

Inspect the active values in both outputs. Use a fresh destination for the last command. Check workspace, thread, grants, endpoint, enabled instances, JSON and observation policy before launch. The `stdio` argument of `codex-mqtt-run PROFILE stdio` continues to refer only to MQTTMCP. That supervisor uses a listening bridge.

## Prepare a controller profile

These examples assume a configured Codex provider with an MQTTMCP registration named `mqtt`, a broker subscription grant for `test/in`, and an existing project directory on the provider. For unattended creation use a local absolute workspace separate from the profile, runtime and Codex home. Substitute your own paths. The selected Markdown file lives on the controller host. Its contents do not register an MCP server, authorize a topic, install a skill or change the workspace.

```ini
codex-controller.json=true
codex-controller.events=true
codex-controller.event-server="mqtt"
codex-controller.event-topic="test/in"
codex-controller.event-workspace="/work/probes"
codex-controller.event-thread="new"
codex-controller.event-policy="context"
codex-controller.instructions-file="/procedures/review-probe.md"
```

Use a readable, nonempty UTF-8 regular file without NUL bytes. The controller reads the file at each fresh creation. A read or validation failure prevents that creation and initial consuming wait. The encoded protocol envelope must fit `--bridge-maximum-frame-bytes`. Config inspection and command previews contain the path. The file contents travel in `thread/start.developerInstructions` through the bridge to the provider and can be visible in raw protocol traces, model input and persisted rollouts. Do not put secrets in the file.

## Private deployment

Run this as one command from the directory containing the profile. The controller owns its bridge, which starts the configured Codex app-server. The terminal remains available for commands. JSON output uses stdout and diagnostics use stderr.

```sh
codex-controller --config-file ./controller.conf --daemonize=false \
  codex-controller-unix --disabled=true \
  codex-controller-stdio --disabled=false remote \
  --exec 'codex-bridge --config-file /dev/null --daemonize=false codex --app-server-transport stdio --app-server-executable codex codex-bridge --disabled=true codex-bridge-stdio --disabled=false'
```

The outer shell passes one `--exec` value. Inside it, use CLI11 double-quoted arguments and backslash escaping for embedded quotes or backslashes. For example, a program path with spaces can begin the value as `'"/opt/local tools/codex-bridge" --config-file /dev/null ...'`. The child is executed directly. `reconnect` waits for the previous bridge to finish. `quit` shuts down the private bridge. Independent providers remain running.

## Shared deployment

Use an existing, owned 0700 runtime directory. Start the bridge once and run the second command from another terminal with the same environment. For an existing listener, run only the second command against its socket.

```sh
codex-bridge --config-file /dev/null --daemonize=false \
  codex --app-server-transport stdio --app-server-executable codex \
  codex-bridge local --sun-path "$XDG_RUNTIME_DIR/review.sock"

codex-controller --config-file ./controller.conf --daemonize=false \
  codex-controller-unix remote --sun-path "$XDG_RUNTIME_DIR/review.sock"
```

The unattended controller requires a grant. For observation without automatic acquisition use `codex-controller --config-file /dev/null codex-controller --json --events=false codex-controller-unix remote --sun-path "$XDG_RUNTIME_DIR/review.sock"`. The bridge’s first-frontend policy can grant authority even to a passive connection. Check the role. Use `release` and `acquire` for deliberate handover. Disable reception first. A late consuming reply may be counted as stale.

## Ask the first question

Check `events status` for a `client.observations` record with `connected`, `providerReady` and `controller` true, a concrete `conversation` ID, and `state` set to `receiving`. The `specialized` flag confirms a successful creation with the selected procedure in the current binding history. False includes unknown provenance on a newly attached ID. Review `reason` and the existing counters if reception is suspended.

With policy `context`, a single admitted measurement produces `inserted=1` and `started=0`. It becomes a named external result. No model request occurs until an operator asks a question. Unattended startup hides app-server notifications. Enter `watch on` to see the streamed answer and `turn/completed` in this terminal. Substitute the reported ID and choose either the plain or the skilled question.

```text
skills --cwd /work/probes
turn <id> Is the last reading within range?
turn <id> --skill review-probe -- Is the last reading within range?
```

`skills` lists the app-server default workspace. An explicit skill must be independently installed, enabled and uniquely discoverable in the target workspace. The controller sends the `$review-probe` mention and the returned name and path as a structured skill input. A discovery error, changed grant or different resolved workspace prevents the prompt. There is no persistent skill default. Use `turn <id> -- --skill literal -- text` or `new -- --skill literal -- text` for literal reserved syntax.

For interactive creation, omit automatic reception with `codex-controller --config-file ./controller.conf codex-controller --events=false`. This form uses the default Unix endpoint unless the file selects another transport. Use `start --cwd /work/probes` to create only, or `new --cwd /work/probes --skill review-probe -- Check the reading` to create and ask once. For the grower’s fresh conversation, select another file in the application section with `codex-controller --config-file /dev/null codex-controller --instructions-file /procedures/grower.md`. The old thread retains its own procedure. Omitting the option preserves ordinary thread creation.

Policy `display` shows the observation locally. Policy `turn` submits the named tool output with empty input. Automatic observations never receive a fabricated question or a skill selection. Native skills are resolved by Codex. The procedure and the MQTT document never substitute for one another.

## Resume and stop

`events disable` then `events enable` retains a known thread ID. Editing the procedure has no effect on a running or explicitly resumed thread. Stop the controller with `quit` and change `codex-controller.event-thread="new"` to the saved ID before restarting a persistent deployment. Remove the creation-only file entry if no further new threads need it. A fresh process with `new` requests a new conversation. For interactive attachment use `resume <id>`. Never retry an uncertain creation without reconciling its identity.

The pinned Codex 0.162.1 server restored a context-backed conversation with its procedure after provider restart in the isolated test. An empty thread without a rollout could not be resumed. Preserve the same provider history and verify the ID after a restart. No replacement thread is created on a failed resume.

Interactive EOF closes the client. Unattended mode stays running at EOF. To stop a shared deployment, use `events disable`, `release` and `quit`. Stop a separately owned bridge from its own terminal when its other clients no longer need it. For independent concurrent observation deployments, use separate bridges. Each frontend SDK instance supports one optional observation binding.
