"""Exercise interactive terminal commands at the public Unix JSONL boundary."""
import json
import os
from pathlib import Path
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

    def test_exit(self):
        for args, expected in (([], 0), (["codex-controller-unix", "--disabled=true"], 1)):
            with self.subTest(args=args):
                stdin = subprocess.PIPE if args else subprocess.DEVNULL
                with subprocess.Popen(self.cmd + args, env=self.env, cwd=self.root, stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
                    self.assertEqual(child.wait(timeout=5), expected, child.communicate())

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

    def launch(self, *extra, role="controller"):
        listener = socket.socket(socket.AF_UNIX)
        self.addCleanup(listener.close)
        listener.settimeout(4)
        listener.bind(str(self.runtime / "codex-bridge.sock"))
        listener.listen(1)
        self.child = subprocess.Popen(self.cmd + list(extra),
                                      env=self.env, cwd=self.root, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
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
        self.launch(*extra)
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

    def test_json_probe(self):
        self.launch(role="observer")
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
        self.assertNotIn("--events", help_result.stdout)
        self.assertNotIn("--event-", help_result.stdout)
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
        self.launch()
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

if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[2:]])
