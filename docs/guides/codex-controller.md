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

Keep all existing suffixes verbatim. Full builds provide `unix`, `ipv4`, `ipv6`, `tls-ipv4`, `tls-ipv6`, `rfcomm`, `rfcomm-tls`, `websocket-ipv4`, `websocket-ipv6`, `wss-ipv4` and `wss-ipv6`. The additional `stdio` instance is disabled by default. Exactly one frontend must be enabled. For example, change `codex-bridge-client-unix.remote.sun-path` to `codex-controller-unix.remote.sun-path` and keep its value. Leave `codex-bridge`, provider instance names, `bridge.connection`, `bridge.controller` unchanged.

The usual XDG defaults are `~/.config` and `~/.local/state`. Keep explicitly selected paths, including any deployment-specific `controller.conf`. Update the contents of those files and any wrapper arguments. In Manager, review the saved listening profile’s readiness executable and configuration. If it explicitly names the retired tool, choose the new executable or a compatible custom wrapper. Save no credentials in the profile. A private CodexUI profile has no separate probe.

```sh
codex-controller --help=expanded
codex-controller --config-file ./controller.conf -S
codex-controller --config-file ./controller.conf --write-config ./reviewed.conf
```

Inspect the active values in both outputs. Use a fresh destination for the last command. Check the endpoint, enabled instances and JSON settings before launch.

## Prepare a controller profile

AISuite 4 retires `--events`, all `--event-*` options, the `events` command and `codex-mqtt-run`. Remove them from wrappers and saved profiles. For automatic observations use the [frontend push API](agent-providers.md#external-observations) or enable the agent in MQTTMCP. The terminal remains an interactive client. It exits at EOF.

```ini
codex-controller.json=true
codex-controller.instructions-file="/procedures/review-probe.md"
```

Use a readable, nonempty UTF-8 regular file without NUL bytes. The controller reads the selected file on fresh creation. Its contents travel through `thread/start.developerInstructions` and can appear in traces, model input and persisted history. Keep secrets out of instructions. Omit the option for ordinary creation.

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

The first frontend can receive control automatically. Check the role, then use `release` and `acquire` for handover. An unattended controller can claim a vacant grant. Stop it before taking exclusive control.

## Ask the first question

Use `start --cwd /work/probes` to create a conversation or `resume <id>` to attach to an existing one. `watch on` enables streamed notifications. Enter the returned thread ID in either example.

```text
skills --cwd /work/probes
turn <id> Is the last reading within range?
turn <id> --skill review-probe -- Is the last reading within range?
```

`skills` lists the app-server default workspace. An explicit skill must be independently installed, enabled and uniquely discoverable in the target workspace. The controller sends the `$review-probe` mention and the returned name and path as a structured skill input. A discovery error, changed grant or different resolved workspace prevents the prompt. There is no persistent skill default. Use `turn <id> -- --skill literal -- text` or `new -- --skill literal -- text` for literal reserved syntax.

To create and ask once use `new --cwd /work/probes --skill review-probe -- Check the reading`. An existing conversation retains the procedure supplied at creation.

## Resume and stop

Save the thread ID and preserve the provider history. An empty thread without a rollout may be unavailable after a restart. Reconcile the identity of an uncertain creation before issuing another creation request. Use `release` and `quit` to leave a shared deployment. Stop a separately owned bridge from its own terminal when its other clients no longer need it.
