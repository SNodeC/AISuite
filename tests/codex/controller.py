"""Exercise terminal commands and unattended startup at the public Unix JSONL boundary."""
import json
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile
import unittest


class Controller(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.runtime = self.root / "run"
        self.runtime.mkdir(mode=0o700)
        self.env = dict(PATH="/usr/bin:/bin", HOME=work.name, TMPDIR=work.name, XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_STATE_HOME=work.name, XDG_CONFIG_HOME=work.name)
        self.cmd = [sys.argv[1], "--config-file", "/dev/null", "codex-controller", "--json"]
        self.events = ["--events", "--event-server", "mqtt", "--event-topic", "test/in", "--event-thread"]
        self.transport = ["codex-controller-unix", "socket", "--retry=false", "--reconnect=false"]

    def test_exit(self):
        for args, expected in (([], 0), (self.events + ["alpha"] + self.transport, 1),
                               (self.events + ["alpha", "codex-controller-unix", "--disabled=true"], 1)):
            with self.subTest(args=args):
                result = subprocess.run(self.cmd + args, env=self.env, cwd=self.root, timeout=5,
                                        stdin=subprocess.DEVNULL, capture_output=True)
                self.assertEqual(result.returncode, expected, result)

    def send(self, **message):
        self.peer.sendall(json.dumps(message).encode() + b"\n")

    def read(self, method):
        request = json.loads(self.stream.readline())["payload"]
        self.assertEqual(request["method"], method)
        self.request = request
        return request["params"]

    def reply(self, **result):
        self.send(kind="appserver", payload={"id": self.request["id"], "result": result})

    def command(self, value):
        self.child.stdin.write(value + "\n")
        self.child.stdin.flush()

    def launch(self, thread=None, *extra, role="controller"):
        listener = socket.socket(socket.AF_UNIX)
        self.addCleanup(listener.close)
        listener.settimeout(4)
        listener.bind(str(self.runtime / "codex-bridge.sock"))
        listener.listen(1)
        self.ready, writer = os.pipe()
        self.addCleanup(os.close, self.ready)
        startup = self.events + [thread, "--event-ready-fd", str(writer)] if thread is not None else []
        self.child = subprocess.Popen(self.cmd + startup + list(extra),
                                      env=self.env, cwd=self.root, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      pass_fds=(writer,))
        os.close(writer)
        self.addCleanup(self.close)
        self.peer, _ = listener.accept()
        self.addCleanup(self.peer.close)
        self.peer.settimeout(3)
        self.stream = self.peer.makefile("rb")
        self.addCleanup(self.stream.close)
        self.send(kind="bridge.connection", event="opened", connectionId="me", role=role)
        self.assertEqual(json.loads(self.child.stdout.readline())["kind"], "client.connection")
        self.assertEqual(json.loads(self.child.stdout.readline())["kind"], "bridge.connection")

    def close(self):
        if self.child.poll() is None:
            self.child.terminate()
        self.child.communicate(timeout=4)

    def provider(self):
        ready = {"kind": "bridge.provider", "state": "ready", "providerGeneration": 1}
        self.send(**ready)
        return ready

    def launch_ready(self, *extra):
        self.launch(None, *extra)
        ready = self.provider()
        self.assertEqual(json.loads(self.child.stdout.readline()), ready)

    def resolve(self):
        params = self.read("thread/read")
        self.assertEqual(params, {"threadId": "alpha"})
        self.reply(thread={"id": "alpha", "status": {"type": "idle"}})

    def barrier(self):
        self.serial = getattr(self, "serial", 0) + 1
        self.command("raw " + json.dumps({"jsonrpc": "2.0", "id": self.serial, "method": "thread/list", "params": {}}))
        self.read("thread/list")
        self.reply(data=[])

    def test_start_creates_only_the_thread(self):
        self.launch_ready()
        self.command("start --cwd /provider/project --model example")
        self.assertEqual(self.read("thread/start"), {"cwd": "/provider/project", "model": "example"})
        self.reply(thread={"id": "one"})
        self.sync_peer()
        self.barrier()

    def test_prompted_new_preserves_options_and_literal_prompt(self):
        self.launch_ready()
        self.command("new --cwd /provider/project -- --skill literal -- keep this")
        self.assertEqual(self.read("thread/start"), {"cwd": "/provider/project"})
        self.reply(thread={"id": "two"})
        self.assertEqual(self.read("turn/start"), {
            "threadId": "two", "input": [{"type": "text", "text": "--skill literal -- keep this"}]})
        self.reply(turn={"id": "t"})
        self.barrier()

    def test_turn_preserves_dashes(self):
        self.launch_ready()
        self.command("turn three --example -- keep  both spaces")
        self.assertEqual(self.read("turn/start"), {
            "threadId": "three", "input": [{"type": "text", "text": "--example -- keep  both spaces"}]})
        self.reply(turn={"id": "t"})
        self.barrier()

    def test_json_probe_overrides_unattended_configuration(self):
        config = self.root / "probe with spaces.conf"
        result = subprocess.run([self.cmd[0], "--write-config", str(config), self.cmd[3], *self.events, "alpha"],
                                env=self.env, cwd=self.root, timeout=5, capture_output=True)
        self.assertEqual(result.returncode, 2, result)
        self.assertIn(".events=true", config.read_text())
        self.cmd[2] = str(config)
        self.launch(None, "--events=false", role="observer")
        self.send(kind="bridge.controller", controllerConnectionId="other")
        self.provider()
        self.barrier()
        self.command("acquire")
        self.assertEqual(json.loads(self.stream.readline()), {"kind": "bridge.controller", "action": "claim"})
        self.send(kind="bridge.controller", controllerConnectionId="me")
        messages = self.sync_peer()
        self.command('raw {"jsonrpc":"2.0","id":91,"method":"account/read","params":{}}')
        self.assertEqual(self.read("account/read"), {})
        self.reply(account=None)
        messages.extend(self.sync_peer())
        self.command("release")
        self.assertEqual(json.loads(self.stream.readline()), {"kind": "bridge.controller", "action": "release"})
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertEqual(self.child.returncode, 0)
        messages.extend(json.loads(line) for line in output.splitlines())
        self.assertTrue(any(m.get("payload", {}).get("id") == 91 for m in messages))
        self.assertFalse(any(m["kind"] in ("client.observations", "client.error") for m in messages))

    def procedure(self, content="Review probe α\n"):
        path = self.root / "procedure's file.md"
        path.write_text(content)
        return path

    def test_instructions_at_creation_only(self):
        path = self.procedure()
        self.launch_ready("--instructions-file", str(path))
        for i, method in enumerate(["start --model fixture", "new --cwd /same -- ask"]):
            text = path.read_text()
            self.command(method)
            expected = {"cwd": "/same"} if i else {"model": "fixture"}
            self.assertEqual(self.read("thread/start"), dict(expected, developerInstructions=text))
            self.reply(thread={"id": str(i)})
            if i:
                self.assertEqual(self.read("turn/start"), {"threadId": "1", "input": [{"type": "text", "text": "ask"}]})
                self.reply(turn={"id": "turn"})
            self.barrier()
            self.procedure("Grow plants β")
        self.command("resume 0")
        self.assertEqual(self.read("thread/resume"), {"threadId": "0"})
        self.reply(thread={"id": "0"})
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertNotIn("Review probe", output)
        self.assertNotIn("Grow plants", output)

    def test_reject_invalid_procedures_before_start(self):
        path = self.root / "read.md"
        self.launch_ready("--instructions-file", str(path))
        for text in (None, b"", b"  \n", b"private\x00content", b"private\xff"):
            if text is not None:
                path.write_bytes(text)
            self.command("new -- question")
            self.barrier()
        with path.open("wb") as file:
            file.truncate(1 << 32)
        self.command("new -- question")
        self.barrier()
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        errors = [json.loads(line)["message"] for line in output.splitlines() if '"client.error"' in line]
        self.assertEqual(len(errors), 6)
        self.assertIn("exceeds the bridge frame limit", errors[-1])
        self.assertTrue(all("--instructions-file" in error and str(path) in error for error in errors))
        self.assertNotIn("private", output)

    def test_unattended_invalid_instructions_no_reception(self):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project), "--instructions-file", str(self.root / "absent"))
        self.provider()
        self.assertEqual(self.child.wait(timeout=4), 1)
        self.assertIn("--instructions-file", self.child.stdout.read())
        self.assertEqual(self.stream.read(), b"")
        self.assertEqual(os.read(self.ready, 64), b"")

    def test_reenable_preserves_created_thread(self):
        project = self.root / "project"
        project.mkdir()
        path = self.procedure()
        self.launch("new", "--event-workspace", str(project), "--instructions-file", str(path))
        self.provider()
        self.assertEqual(self.read("thread/start"), {"cwd": str(project), "developerInstructions": path.read_text()})
        self.reply(thread={"id": "saved"})
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "saved")
        pending = self.request["id"]
        self.command("events disable")
        self.barrier()
        path.write_text("changed")
        self.command("events enable")
        self.barrier()
        self.send(kind="appserver", payload={"id": pending, "result": {"data": []}})
        self.assertEqual(self.read("thread/read"), {"threadId": "saved"})
        self.command("events status")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        reports = [json.loads(line) for line in output.splitlines() if '"client.observations"' in line]
        self.assertFalse(reports[0]["specialized"])
        active = [r for r in reports if r["state"] == "checking" and r["conversation"] == "saved"]
        self.assertTrue(active and all(r["specialized"] and r["connected"] for r in active))
        self.assertTrue(reports[-1]["specialized"])
        self.assertEqual(reports[-1]["conversation"], "saved")
        self.assertFalse(reports[-1]["connected"])
        self.assertNotIn("Review probe", output)
        self.assertNotIn("changed", output)

    def test_known_id_never_reloads_file(self):
        self.launch("alpha", "--instructions-file", str(self.root / "absent"))
        self.provider()
        self.assertEqual(self.read("thread/read"), {"threadId": "alpha"})
        self.reply(thread={"id": "alpha", "status": {"type": "notLoaded"}})
        self.assertEqual(self.read("thread/resume"), {"threadId": "alpha"})
        self.reply(thread={"id": "alpha", "status": {"type": "idle"}})
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "alpha")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertNotIn('"specialized":true', output)

    def test_pending_instruction_identity(self):
        project = self.root / "project"
        project.mkdir()
        path = self.procedure()
        self.launch("new", "--event-workspace", str(project), "--instructions-file", str(path))
        self.provider()
        self.assertEqual(self.read("thread/start")["developerInstructions"], path.read_text())
        first = self.request["id"]
        self.command("events disable")
        self.barrier()
        path.write_text("second")
        self.command("events enable")
        self.barrier()
        self.send(kind="appserver", payload={"id": first, "result": {"thread": {"id": "retired"}}})
        self.assertEqual(self.read("thread/start"), {"cwd": str(project), "developerInstructions": "second"})
        self.reply(thread={"id": "correct"})
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "correct")

    def test_creation_interrupted_by_provider_restart(self):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project), "--instructions-file", str(self.procedure()))
        self.provider()
        self.read("thread/start")
        self.command("events suspend")
        self.barrier()
        self.send(kind="bridge.provider", state="disconnected", providerGeneration=1)
        self.send(kind="bridge.provider", state="ready", providerGeneration=2)
        self.sync_peer()
        self.command("events enable")
        self.barrier()
        self.command("events status")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        reports = [json.loads(line) for line in output.splitlines() if '"client.observations"' in line]
        self.assertTrue(any(r["uncertain"] == 1 and "unresolved" in r["reason"] and not r["specialized"] for r in reports))

    def test_new_with_skill_refuses_changed_workspace(self):
        self.launch_ready()
        self.command("new --skill sample -- ask")
        self.assertEqual(self.read("skills/list"), {})
        self.reply(data=[{"cwd": "/resolved", "skills": [{"name": "sample", "enabled": True, "path": "/s"}], "errors": []}])
        self.assertEqual(self.read("thread/start"), {})
        self.reply(thread={"id": "new-project", "cwd": "/different"})
        self.expect_error("prompt withheld")
        self.barrier()
        self.command("quit")
        self.child.communicate(timeout=4)

    def test_grant_revocation_during_prompted_creation(self):
        self.launch_ready("--instructions-file", str(self.procedure()))
        self.command("new ask")
        self.assertIn("developerInstructions", self.read("thread/start"))
        self.send(kind="bridge.controller", controllerConnectionId="other")
        self.send(kind="bridge.controller", controllerConnectionId="me")
        self.reply(thread={"id": "late"})
        self.expect_error("operation cancelled")
        self.barrier()
        self.command("quit")
        self.child.communicate(timeout=4)

    def test_native_skill_inputs(self):
        self.launch_ready()
        skill = {"name": "review-probe", "enabled": True, "path": "/provider/review probe/SKILL.md"}
        for method in ["skills --cwd /actual", "turn alpha --skill review-probe -- why?",
                       "new --skill review-probe --cwd /actual -- why?"]:
            self.command(method)
            if method.startswith("turn"):
                self.assertEqual(self.read("thread/read"), {"threadId": "alpha"})
                self.reply(thread={"id": "alpha", "cwd": "/actual"})
            self.assertEqual(self.read("skills/list"), {"cwds": ["/actual"]})
            self.reply(data=[{"cwd": "/actual", "skills": [skill], "errors": []}])
            if method.startswith("new"):
                self.assertEqual(self.read("thread/start"), {"cwd": "/actual"})
                self.reply(thread={"id": "beta", "cwd": "/actual"})
            if not method.startswith("skills"):
                self.assertEqual(self.read("turn/start"), {
                    "threadId": "alpha" if method.startswith("turn") else "beta",
                    "input": [{"type": "text", "text": "$review-probe why?"},
                              {"type": "skill", "name": skill["name"], "path": skill["path"]}]})
                self.reply(turn={"id": "t"})
            self.barrier()
        self.command("turn alpha -- --skill literal -- text")
        self.assertEqual(self.read("turn/start")["input"], [{"type": "text", "text": "--skill literal -- text"}])

    def test_unresolvable_skills_and_grant_loss(self):
        self.launch_ready()
        skill = {"name": "x", "enabled": True, "path": "/skills/x/SKILL.md"}
        for skills, errors, expected in [([], [], "skill not found"), ([dict(skill, enabled=False)], [], "skill disabled"),
                                         ([skill, skill], [], "ambiguous skill"), ([skill], [{"message": "failure"}], "discovery failed"),
                                         ([skill], [], "cancelled")]:
            self.command("new --skill x -- ask")
            self.assertEqual(self.read("skills/list"), {})
            if skills == [skill] and not errors:
                self.send(kind="bridge.controller", controllerConnectionId="other")
                self.send(kind="bridge.controller", controllerConnectionId="me")
            self.reply(data=[{"cwd": "/provider", "skills": skills, "errors": errors}])
            self.expect_error(expected)
            self.barrier()
        self.command("quit")
        self.child.communicate(timeout=4)

    def test_saved_controller_names(self):
        path = self.procedure()
        config = self.root / "controller.conf"
        common = dict(env=self.env, cwd=self.root, timeout=5, capture_output=True, text=True)
        help_result = subprocess.run([self.cmd[0], "--help=expanded"], **common)
        self.assertEqual(help_result.returncode, 2)
        self.assertIn("codex-controller-stdio [OPTIONS]", help_result.stdout)
        self.assertIn("--instructions-file", help_result.stdout)
        self.assertNotIn("codex-bridge-client", help_result.stdout)
        result = subprocess.run([self.cmd[0], "--write-config", config, "codex-controller", "--instructions-file", path,
                                 "--json", "codex-controller-unix", "remote", "--sun-path", str(self.root / "a b")], **common)
        self.assertEqual(result.returncode, 2, result)
        saved = config.read_text()
        result = subprocess.run([self.cmd[0], "--config-file", config, "-S"], **common)
        self.assertEqual(result.returncode, 2)
        for key in ["codex-controller.instructions-file", "codex-controller.json", "codex-controller-unix.remote.sun-path"]:
            entry, = [line for line in saved.splitlines() if line.startswith(key + "=")]
            self.assertIn(entry, result.stdout)
        self.assertNotIn("Review probe", saved + result.stdout + result.stderr)

    def test_raw_envelope_admission(self):
        self.launch("alpha")
        invalid = [
            {"jsonrpc": "2.0", "id": 88, "method": "turn/start", "params": {"threadId": "alpha"}, "result": None},
            {"jsonrpc": "2.0", "id": 88, "method": "turn/start", "error": {}},
            {"jsonrpc": "2.0", "id": 88, "params": {}, "result": {}},
            {"id": 88, "method": "thread/list"},
        ]
        for message in invalid:
            self.command("raw " + json.dumps(message))
        self.command('raw {"jsonrpc":"2.0","id":88,"method":"thread/list","params":{}}')
        self.read("thread/list")
        self.assertEqual(self.request["id"], 88)
        self.reply(data=[])
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertEqual(output.count("raw requires one valid app-server JSON-RPC message"), len(invalid))

    def test_disable_then_suspend_before_provider(self):
        self.launch("alpha")
        for action in ("disable", "suspend", "resume", "status"):
            self.command("events " + action)
        self.barrier()
        self.provider()
        self.assertTrue(select.select([self.ready], [], [], 2)[0])
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        self.barrier()
        self.command("events enable")
        self.resolve()

    def test_disable_then_suspend_during_resolution(self):
        self.launch("alpha")
        self.provider()
        self.read("thread/read")
        old = self.request["id"]
        for action in ("disable", "suspend", "resume", "status"):
            self.command("events " + action)
        self.barrier()
        self.send(kind="appserver", payload={"id": old, "result": {}})
        self.barrier()
        self.command("events enable")
        self.resolve()
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertNotIn('"state":"suspended"', output)

    def test_repeat_enable_during_creation(self):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        self.provider()
        self.read("thread/start")
        creating = self.request["id"]
        self.command("events enable")
        self.barrier()
        self.send(kind="appserver", payload={"id": creating, "result": {"thread": {"id": "created"}}})
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "created")

    def test_repeat_enable_through_startup_and_wait(self):
        self.launch("alpha")
        self.command("events enable")
        self.barrier()
        self.provider()
        for method, result in (
            ("thread/read", {"thread": {"id": "alpha", "status": {"type": "idle"}}}),
            ("mcpServerStatus/list", {"data": [{"name": "mqtt", "tools": {"mqtt_wait": {}}}]}),
            ("mcpServer/tool/call", {"structuredContent": {"connected": True, "waits": 0}}),
            ("mcpServer/tool/call", {"structuredContent": {"subscriptions": [
                {"filter": "test/in", "desired": True, "state": "active"}]}}),
            ("mcpServer/tool/call", {"structuredContent": {"status": "timeout"}}),
        ):
            params = self.read(method)
            request_id = self.request["id"]
            self.command("events enable")
            self.command("events enable")
            self.barrier()
            self.send(kind="appserver", payload={"id": request_id, "result": result})
        self.assertEqual(params["tool"], "mqtt_wait")
        self.assertEqual(self.read("mcpServer/tool/call")["tool"], "mqtt_status")
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertEqual(self.child.returncode, 0)
        self.assertNotIn('"state":"suspended"', output)
        self.assertNotIn('"state":"draining"', output)

    def test_disable_during_new(self):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        self.provider()
        self.read("thread/start")
        creating = self.request["id"]
        self.command("events disable")
        self.barrier()
        self.send(kind="appserver", payload={"id": creating, "result": {"thread": {"id": "alpha"}}})
        self.command("events suspend")
        self.command("events resume")
        self.barrier()
        self.command("events enable")
        self.resolve()

    def test_disable_paused_startup(self):
        self.launch("alpha")
        self.command("events suspend")
        self.barrier()
        self.provider()
        self.assertTrue(select.select([self.ready], [], [], 2)[0])
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        for action in ("disable", "suspend", "resume"):
            self.command("events " + action)
        self.barrier()
        self.command("events enable")
        self.resolve()

    def test_suspend_resume_before_provider(self):
        self.launch("alpha")
        self.command("events suspend")
        self.command("events resume")
        self.barrier()
        self.provider()
        self.resolve()

    def test_terminal_after_retry(self):
        retry = ["codex-controller-unix", "socket", "--retry=true", "--retry-on-fatal=true", "--retry-tries=1",
                 "--retry-timeout=1", "--reconnect=false"]
        result = subprocess.run(self.cmd + self.events + ["alpha"] + retry, env=self.env, cwd=self.root, timeout=6,
                                stdin=subprocess.DEVNULL, capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"retries=1", result.stdout + result.stderr)

    def test_early_disconnect(self):
        self.launch("alpha")
        self.peer.shutdown(socket.SHUT_RDWR)
        self.assertEqual(self.child.wait(timeout=2), 1)

    def test_early_quit(self):
        self.launch("alpha")
        self.command("quit")
        self.assertEqual(self.child.wait(timeout=2), 0)

    def prepare_source(self):
        self.read("mcpServerStatus/list")
        self.reply(data=[{"name": "mqtt", "tools": {"mqtt_wait": {}}}])
        self.assertEqual(self.read("mcpServer/tool/call")["tool"], "mqtt_status")
        self.reply(structuredContent={"connected": True, "waits": 0})
        self.assertEqual(self.read("mcpServer/tool/call")["tool"], "mqtt_subscriptions")
        self.reply(structuredContent={"subscriptions": [{"filter": "test/in", "desired": True, "state": "active"}]})
        self.assertEqual(self.read("mcpServer/tool/call")["tool"], "mqtt_wait")
        return self.request["id"]

    def deliver(self, wait, sample_id=1):
        import time
        document = dict(id=sample_id, topic="test/in", encoding="utf8", payload="data", bytes=4,
                        retained=False, dup=False, qos=0, receivedMs=time.time_ns() // 1000000)
        self.send(kind="appserver", payload={"id": wait, "result": {"structuredContent": {"status": "message", "message": document}}})

    def notify(self, method, **params):
        self.send(kind="appserver", payload={"method": method, "params": {"threadId": "alpha", **params}})

    def sync_peer(self):
        # Wait until the controller has processed earlier frames before issuing a stdin barrier.
        self.send(kind="bridge.diagnostic", code="marker")
        frames = []
        frame = json.loads(self.child.stdout.readline())
        while frame.get("code") != "marker":
            frames.append(frame)
            frame = json.loads(self.child.stdout.readline())
        return frames

    def expect_error(self, message):
        errors = [frame["message"] for frame in self.sync_peer() if frame["kind"] == "client.error"]
        self.assertIn(message, "\n".join(errors))

    def interrupt_existing(self, command):
        self.launch("alpha", "--event-policy", "turn")
        self.command("events disable")
        self.barrier()
        self.provider()
        self.assertTrue(select.select([self.ready], [], [], 2)[0])
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        self.command("turn alpha test")
        self.read("turn/start")
        turn = {"id": "T", "status": "inProgress", "items": []}
        self.reply(turn=turn)
        self.notify("turn/started", turn=turn)
        self.sync_peer()
        self.command("events enable")
        self.read("thread/read")
        active = {"type": "active", "activeFlags": []}
        self.notify("thread/status/changed", status=active)
        self.reply(thread={"id": "alpha", "status": active})
        wait = self.prepare_source()
        self.command(command)
        self.assertEqual(self.read("turn/interrupt"), {"threadId": "alpha", "turnId": "T"})
        self.reply()
        self.deliver(wait)
        self.notify("thread/status/changed", status={"type": "idle"})
        self.sync_peer()
        self.barrier()
        self.notify("turn/completed", turn={**turn, "status": "interrupted"})
        self.resolve()
        params = self.read("turn/start")
        self.assertEqual(params["input"], [])
        self.assertEqual(json.loads(params["toolOutput"]["output"])["payload"], "data")

    def test_interrupt_existing_typed(self):
        self.interrupt_existing("interrupt alpha T")

    def test_interrupt_existing_raw(self):
        self.interrupt_existing('raw {"jsonrpc":"2.0","id":900,"method":"turn/interrupt","params":{"threadId":"alpha","turnId":"T"}}')

    def completed_before_binding(self, action, raw, late):
        self.launch("alpha", "--event-policy", "turn", "--event-interval-ms", "60000", "--event-max-age-ms", "1000")
        self.command("events " + action)
        self.barrier()
        self.provider()
        self.assertTrue(select.select([self.ready], [], [], 2)[0])
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        self.command("turn alpha test")
        self.read("turn/start")
        turn = {"id": "T", "status": "inProgress", "items": []}
        self.reply(turn=turn)
        self.notify("turn/started", turn=turn)
        self.notify("turn/completed", turn={**turn, "status": "completed"})
        self.sync_peer()
        params = {"threadId": "alpha", "turnId": "T"}
        self.command("raw " + json.dumps({"jsonrpc": "2.0", "id": 928, "method": "turn/interrupt", "params": params})
                     if raw else "interrupt alpha T")
        self.assertEqual(self.read("turn/interrupt"), params)
        interrupt = self.request["id"]
        if not late:
            self.reply()
            self.sync_peer()
        self.command("events resume" if action == "suspend" else "events enable")
        self.resolve()
        wait = self.prepare_source()
        if late:
            self.send(kind="appserver", payload={"id": interrupt, "result": {}})
        self.notify("thread/status/changed", status={"type": "idle"})
        self.deliver(wait, 42)
        self.expect_eligible_turn(42)

    def expect_eligible_turn(self, sample_id):
        self.sync_peer()
        # A barrier arriving first exposes an obsolete hold without waiting for expiry.
        self.command('raw {"jsonrpc":"2.0","id":903,"method":"thread/list","params":{}}')
        self.assertEqual(self.read("thread/read"), {"threadId": "alpha"})
        eligibility = self.request["id"]
        self.read("thread/list")
        self.reply(data=[])
        self.send(kind="appserver", payload={"id": eligibility, "result": {"thread": {"id": "alpha", "status": {"type": "idle"}}}})
        params = self.read("turn/start")
        self.assertEqual(params["threadId"], "alpha")
        self.assertEqual(json.loads(params["toolOutput"]["output"])["id"], sample_id)

    def test_prebind_suspend_typed_early(self):
        self.completed_before_binding("suspend", False, False)

    def test_prebind_suspend_typed_late(self):
        self.completed_before_binding("suspend", False, True)

    def test_prebind_suspend_raw_early(self):
        self.completed_before_binding("suspend", True, False)

    def test_prebind_suspend_raw_late(self):
        self.completed_before_binding("suspend", True, True)

    def test_prebind_disable_typed_early(self):
        self.completed_before_binding("disable", False, False)

    def test_prebind_disable_typed_late(self):
        self.completed_before_binding("disable", False, True)

    def test_prebind_disable_raw_early(self):
        self.completed_before_binding("disable", True, False)

    def test_prebind_disable_raw_late(self):
        self.completed_before_binding("disable", True, True)

    def test_ordinary_interrupt_before_suspend(self):
        self.rearm_interruption("interrupt alpha T", "suspend", "resume", False)

    def test_ordinary_interrupt_after_reenable(self):
        raw = 'raw {"jsonrpc":"2.0","id":902,"method":"turn/interrupt","params":{"threadId":"alpha","turnId":"T"}}'
        self.rearm_interruption(raw, "disable", "enable", True)

    def test_suspend_then_interrupt_typed(self):
        self.rearm_interruption("interrupt alpha T", "suspend", "resume", False, during=True)

    def test_suspend_then_interrupt_raw(self):
        raw = 'raw {"jsonrpc":"2.0","id":902,"method":"turn/interrupt","params":{"threadId":"alpha","turnId":"T"}}'
        self.rearm_interruption(raw, "suspend", "resume", True, during=True)

    def rearm_interruption(self, command, stop, start, late, during=False):
        self.launch("alpha", "--event-policy", "turn")
        self.provider()
        self.resolve()
        retired = self.prepare_source()
        turn = {"id": "T", "status": "inProgress", "items": []}

        def disarm():
            self.command("events " + stop)
            self.barrier()
            self.deliver(retired)
            self.sync_peer()
            self.barrier()

        if during:
            disarm()
            # A normal read can identify work whose start the observation binding never witnessed.
            self.command('raw {"jsonrpc":"2.0","id":903,"method":"thread/read","params":{"threadId":"alpha","includeTurns":true}}')
            self.assertTrue(self.read("thread/read")["includeTurns"])
            self.reply(thread={"id": "alpha", "status": {"type": "active", "activeFlags": []}, "turns": [turn]})
        else:
            self.command("turn alpha test")
            self.read("turn/start")
            self.reply(turn=turn)
            self.notify("turn/started", turn=turn)
        self.sync_peer()
        self.command(command)
        self.assertEqual(self.read("turn/interrupt"), {"threadId": "alpha", "turnId": "T"})
        interrupt = self.request["id"]
        if not late:
            self.reply()
            self.sync_peer()
        if not during:
            disarm()
        self.command("events " + start)
        self.resolve()
        wait = self.prepare_source()
        if late:
            self.send(kind="appserver", payload={"id": interrupt, "result": {}})
        self.deliver(wait, 2)
        self.notify("thread/status/changed", status={"type": "idle"})
        self.sync_peer()
        self.barrier()
        self.notify("turn/completed", turn={**turn, "status": "interrupted"})
        self.resolve()
        self.assertEqual(json.loads(self.read("turn/start")["toolOutput"]["output"])["id"], 2)

    def test_closed_before_start_ack(self):
        self.resume_retired("thread/closed")

    def test_archived_before_interrupt_ack(self):
        self.resume_retired("thread/archived")

    def resume_retired(self, retirement):
        self.launch("alpha", "--event-policy", "turn")
        self.provider()
        self.resolve()
        old = self.prepare_source()
        self.command("turn alpha test")
        self.read("turn/start")
        turn = {"id": "old", "status": "inProgress", "items": []}
        self.notify("turn/started", turn=turn)
        result = {"turn": turn}
        if retirement == "thread/archived":
            self.reply(turn=turn)
            self.sync_peer()
            self.command("interrupt alpha old")
            self.read("turn/interrupt")
            result = {}
        request = self.request["id"]
        self.notify(retirement)
        self.deliver(old)
        if retirement == "thread/archived":
            self.notify("thread/unarchived")
        self.sync_peer()
        self.barrier()
        self.command("events enable")
        self.read("thread/read")
        self.reply(thread={"id": "alpha", "status": {"type": "notLoaded"}})
        self.assertEqual(self.read("thread/resume")["threadId"], "alpha")
        self.reply(thread={"id": "alpha", "status": {"type": "idle"}, "turns": []})
        wait = self.prepare_source()
        self.send(kind="appserver", payload={"id": request, "result": result})
        self.deliver(wait, 2)
        self.expect_eligible_turn(2)

    def test_interrupted_event_survives_resume(self):
        self.launch("alpha", "--event-policy", "turn", "--event-interval-ms", "60000")
        self.provider()
        self.resolve()
        self.deliver(self.prepare_source())
        self.resolve()
        self.assertEqual(json.loads(self.read("turn/start")["toolOutput"]["output"])["id"], 1)
        turn = {"id": "T", "status": "inProgress", "items": []}
        self.reply(turn=turn)
        self.notify("turn/started", turn=turn)
        self.sync_peer()
        self.command("events suspend")
        self.command("events resume")
        self.read("thread/read")
        active = {"type": "active", "activeFlags": []}
        self.notify("thread/status/changed", status=active)
        self.reply(thread={"id": "alpha", "status": active})
        wait = self.prepare_source()
        self.command("interrupt alpha T")
        self.assertEqual(self.read("turn/interrupt"), {"threadId": "alpha", "turnId": "T"})
        self.reply()
        self.deliver(wait, 2)
        self.notify("thread/status/changed", status={"type": "idle"})
        self.sync_peer()
        self.barrier()
        self.notify("turn/completed", turn={**turn, "status": "interrupted"})
        self.resolve()
        self.assertEqual(json.loads(self.read("turn/start")["toolOutput"]["output"])["id"], 2)
        self.reply(turn={**turn, "id": "U"})
        self.notify("turn/completed", turn={**turn, "status": "interrupted"})
        self.notify("turn/completed", turn={**turn, "id": "U", "status": "completed"})
        self.sync_peer()
        self.command("events status")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        reports = [json.loads(line) for line in output.splitlines() if '"client.observations"' in line]
        self.assertEqual(tuple(reports[-1][field] for field in ("started", "interrupted", "completed", "uncertain", "dropped")),
                         (2, 1, 1, 0, 0))

    def test_stale_unloaded_eligibility(self):
        self.stale_eligibility("notLoaded")

    def test_stale_idle_eligibility(self):
        self.stale_eligibility("idle")

    def stale_eligibility(self, snapshot):
        self.launch("alpha", "--event-policy", "turn")
        self.provider()
        self.resolve()
        self.deliver(self.prepare_source())
        self.read("thread/read")
        old = self.request["id"]
        self.command("resume alpha")
        self.read("thread/resume")
        self.reply(thread={"id": "alpha", "status": {"type": "idle"}})
        self.notify("thread/status/changed", status={"type": "idle"})
        self.send(kind="appserver", payload={"id": old, "result": {"thread": {"id": "alpha", "status": {"type": snapshot}}}})
        self.sync_peer()
        self.command("threads")
        self.assertEqual(self.read("thread/read"), {"threadId": "alpha"})
        fresh = self.request["id"]
        self.read("thread/list")
        self.reply(data=[])
        self.send(kind="appserver", payload={"id": fresh, "result": {"thread": {"id": "alpha", "status": {"type": "idle"}}}})
        self.assertEqual(self.read("turn/start")["input"], [])

    def test_terminal(self):
        self.launch("alpha", "--event-policy", "turn")
        self.provider()
        self.resolve()
        self.deliver(self.prepare_source())
        self.resolve()
        self.assertEqual(self.read("turn/start")["input"], [])
        self.reply(turn={"id": "event", "status": "inProgress"})
        self.send(kind="appserver", payload={"method": "thread/status/changed",
                                            "params": {"threadId": "alpha", "status": {"type": "systemError"}}})
        for thread in ("other", "alpha", "alpha"):
            self.send(kind="appserver", payload={"method": "turn/completed",
                                                "params": {"threadId": thread, "turn": {"id": "event", "status": "failed"}}})
        self.sync_peer()
        self.command("threads")
        self.read("thread/list")
        self.command("events status")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        reports = [json.loads(line) for line in output.splitlines() if '"client.observations"' in line]
        self.assertEqual(reports[-1]["state"], "suspended")
        self.assertEqual((reports[-1]["started"], reports[-1]["failed"], reports[-1]["interrupted"]), (1, 1, 0))

    def test_workspace(self):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        self.provider()
        self.assertEqual(self.read("thread/start"), {"cwd": str(project)})
        self.reply(thread={"id": "created"})
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "created")
        self.command("quit")
        self.assertEqual(self.child.wait(timeout=3), 0)

    def test_suspend_creation(self):
        self.creation(False)

    def test_resume_before_created(self):
        self.creation(True)

    def test_multiple_decisions_during_creation(self):
        self.creation(True, repeat=True)

    def creation(self, resume_early, repeat=False):
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        self.provider()
        self.read("thread/start")
        self.command("events suspend")
        self.assertTrue(select.select([self.ready], [], [], 2)[0])
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        creating = self.request["id"]
        if resume_early:
            self.command("events resume")
        if repeat:
            self.command("events suspend")
            self.command("events resume")
        self.command("threads")
        self.read("thread/list")
        self.send(kind="appserver", payload={"id": creating, "result": {"thread": {"id": "alpha"}}})
        if not resume_early:
            self.sync_peer()
            self.command("threads")
            self.read("thread/list")
            self.command("events resume")
        self.resolve()
        self.assertEqual(self.read("mcpServerStatus/list")["threadId"], "alpha")

    def test_config_workspace(self):
        config = self.root / "profile" / "client.conf"
        config.parent.mkdir()
        config.touch()
        self.cmd[2] = str(config)
        link = self.root / "link"
        link.symlink_to(config.parent)
        self.invalid_workspace(link)

    def linked_config(self):
        profile = self.root / "profile"
        private = self.root / "private"
        profile.mkdir()
        private.mkdir()
        real = private / "client.conf"
        real.touch()
        alias = profile / "client.conf"
        alias.symlink_to(real)
        self.cmd[2] = str(alias)
        return profile, private

    def test_workspace_config_file_target(self):
        _, private = self.linked_config()
        self.invalid_workspace(private)

    def test_workspace_config_file_target_child(self):
        _, private = self.linked_config()
        child = private / "subdir"
        child.mkdir()
        self.invalid_workspace(child)

    def test_workspace_config_file_link_parent(self):
        profile, _ = self.linked_config()
        self.invalid_workspace(profile)

    def test_workspace_config_file_separate(self):
        self.linked_config()
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        self.provider()
        self.assertEqual(self.read("thread/start"), {"cwd": str(project)})

    def test_workspace_config_file_target_parent(self):
        profile, private = self.linked_config()
        nested = private / "nested"
        nested.mkdir()
        (private / "client.conf").rename(nested / "client.conf")
        (private / "client.conf").symlink_to(nested / "client.conf")
        self.assertTrue((profile / "client.conf").is_file())
        self.invalid_workspace(private)

    def test_configuration_target_gone_before_creation(self):
        _, private = self.linked_config()
        project = self.root / "project"
        project.mkdir()
        self.launch("new", "--event-workspace", str(project))
        (private / "client.conf").rename(private / "retired.conf")
        self.provider()
        self.assertEqual(self.stream.readline(), b"")
        self.assertEqual(self.child.wait(timeout=3), 1)

    def test_runtime_workspace(self):
        self.invalid_workspace(self.runtime)

    def test_codex_workspace(self):
        home = self.root / "codex"
        home.mkdir()
        self.env["CODEX_HOME"] = str(home)
        self.invalid_workspace(home)

    def test_default_codex_workspace(self):
        home = self.root / ".codex"
        home.mkdir()
        self.invalid_workspace(home)

    def test_missing_directory(self):
        self.invalid_workspace(self.root / "absent")

    def test_relative_workspace(self):
        self.invalid_workspace(".")

    def invalid_workspace(self, path):
        self.launch("new", "--event-workspace", str(path))
        self.provider()
        self.assertEqual(self.stream.readline(), b"")
        self.assertEqual(self.child.wait(timeout=3), 1)

    def test_resume_workspace(self):
        self.launch("alpha", "--event-workspace", str(self.root / "absent"))
        self.provider()
        self.read("thread/read")
        self.reply(thread={"id": "alpha", "status": {"type": "notLoaded"}})
        self.assertEqual(self.read("thread/resume"), {"threadId": "alpha"})

    def test_missing_workspace(self):
        self.launch("new")
        self.provider()
        self.assertEqual(self.stream.readline(), b"")
        self.assertEqual(self.child.wait(timeout=3), 1)

    def lifecycle(self, phase, action):
        self.launch("alpha")
        if phase != "provider":
            self.provider()
            if phase == "resolution":
                self.read("thread/read")
            else:
                self.resolve()
                self.read("mcpServerStatus/list")
                self.reply(data=[{"name": "mqtt", "tools": {"mqtt_wait": {}}}])
                self.assertEqual(self.read("mcpServer/tool/call")["tool"], "mqtt_status")
        if phase != "provider":
            self.old = self.request["id"]
        self.command("events " + action)
        self.command('raw {"jsonrpc":"2.0","id":777,"method":"thread/list","params":{}}')
        self.read("thread/list")
        self.reply(data=[])
        if phase == "provider":
            self.provider()
        self.assertTrue(select.select([self.ready], [], [], 2)[0], "no disarmed readiness")
        self.assertEqual(os.read(self.ready, 64), b"ready\n")
        self.command("events status")
        self.command("threads")
        self.read("thread/list")
        self.reply(data=[])
        self.command("events " + ("resume" if action == "suspend" else "enable"))
        if phase != "provider":
            self.send(kind="appserver", payload={"id": self.old, "result": {}})
        self.resolve()
        self.read("mcpServerStatus/list")
        self.command("quit")
        output, _ = self.child.communicate(timeout=4)
        self.assertEqual(self.child.returncode, 0)
        self.assertIn('"state":"' + ("disabled" if action == "disable" else "suspended") + '"', output)

    def test_disable_before_ready(self):
        self.lifecycle("provider", "disable")

    def test_suspend_before_ready(self):
        self.lifecycle("provider", "suspend")

    def test_disable_resolving(self):
        self.lifecycle("resolution", "disable")

    def test_suspend_resolving(self):
        self.lifecycle("resolution", "suspend")

    def test_disable_preparing(self):
        self.lifecycle("source", "disable")

    def test_suspend_preparing(self):
        self.lifecycle("source", "suspend")


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[2:]])
