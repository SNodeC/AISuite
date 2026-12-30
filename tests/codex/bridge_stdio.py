"""Exercise the real bridge with independent frontend and provider streams."""
import errno
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest


class BridgeFixture(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.runtime = self.root / "run"
        self.runtime.mkdir(mode=0o700)
        self.env = dict(PATH="/usr/bin:/bin", HOME=work.name, TMPDIR=work.name, XDG_RUNTIME_DIR=str(self.runtime),
                        XDG_STATE_HOME=work.name, XDG_CONFIG_HOME=work.name)
        self.provider = self.root / "fake app server"
        self.provider.symlink_to(sys.argv[2])
        self.command = [sys.argv[1], "--config-file", "/dev/null"]
        self.base = self.command + ["--daemonize=false", "--log-console", "stdout"]
        self.owned = ["codex", "--app-server-transport", "stdio", "--app-server-executable", str(self.provider)]
        self.frontend = ["codex-bridge", "--disabled=true", "codex-bridge-stdio", "--disabled=false"]
        self.options = self.owned + self.frontend

    def inspect(self, *args):
        process = subprocess.run(self.base + list(args), env=self.env, cwd=self.root, capture_output=True,
                                 input=b"", timeout=5)
        self.assertEqual(process.returncode, 2, process.stderr)
        self.assertNotIn(b"app-server spawned", process.stderr)
        self.assertNotIn(b"frontend connected", process.stderr)
        return process.stdout

    def launch(self, argv, **kwargs):
        self.log = tempfile.TemporaryFile()
        self.addCleanup(self.log.close)
        self.child = subprocess.Popen(argv, cwd=self.root, env=self.env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      stderr=self.log, bufsize=0, **kwargs)
        self.addCleanup(self.close, self.child)

    @staticmethod
    def close(child):
        with child:
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()
                    raise

    def diagnostics(self):
        return os.pread(self.log.fileno(), os.fstat(self.log.fileno()).st_size, 0)

    def read(self, **expected):
        while True:
            self.assertTrue(select.select([self.stream], [], [], 4)[0], self.diagnostics())
            line = self.stream.readline()
            self.assertTrue(line, self.diagnostics())
            message = json.loads(line)
            if expected.items() <= message.items():
                return message

    def connected(self, stream):
        self.stream = stream
        opened = self.read(kind="bridge.connection", event="opened")
        self.assertEqual(opened["role"], "controller")
        self.read(kind="bridge.provider", state="ready")
        self.assertFalse((self.runtime / "codex-bridge.sock").exists())

    def only_child(self, parent, program):
        children = Path(f"/proc/{parent}/task/{parent}/children").read_text().split()
        self.assertEqual(len(children), 1)
        pid = int(children[0])
        process = Path(f"/proc/{pid}")
        self.assertIn(os.fsencode(program), (process / "cmdline").read_bytes().split(b"\0"))
        # Under user-mode emulation /exe names the interpreter. Check the loaded file's identity.
        image = os.stat(program)
        device = f"{os.major(image.st_dev):02x}:{os.minor(image.st_dev):02x}"
        with (process / "maps").open("rb") as mappings:
            self.assertIn([device.encode(), str(image.st_ino).encode()], (row.split(None, 5)[3:5] for row in mappings))
        return pid

    def ready(self, stream):
        self.connected(stream)
        self.pid = self.only_child(self.child.pid, self.provider)

    def exchange(self, writer, wire="stdio-jsonl"):
        def send(**message):
            writer.write(json.dumps(message).encode() + b"\n")

        send(kind="appserver", payload={"jsonrpc": "2.0", "id": 7, "method": "thread/list", "params": {}})
        reply = self.read(kind="appserver")["payload"]
        self.assertEqual(reply["id"], 7)
        self.assertEqual(reply["result"]["wire"], wire)
        self.assertEqual(self.read(kind="appserver")["payload"]["method"], "thread/name/updated")
        send(kind="bridge.controller", action="release")
        self.read(kind="bridge.controller", controllerConnectionId=None)
        send(kind="appserver", payload={"jsonrpc": "2.0", "id": 8, "method": "turn/start", "params": {}})
        self.assertEqual(self.read(kind="appserver")["payload"]["error"]["code"], -32001)

    def stopped(self, expected=0):
        self.assertEqual(self.child.wait(timeout=5), expected, self.diagnostics())
        self.assertFalse(Path(f"/proc/{self.pid}").exists())
        for line in self.stream:
            self.assertIn("kind", json.loads(line))

    def controller(self, *args):
        self.bridge = self.root / """owned bridge's "quoted" $name"""
        self.bridge.symlink_to(sys.argv[1])
        child = [str(self.bridge), "--config-file", "/dev/null", "--daemonize=false", *self.options]
        return [sys.argv[3], "--config-file", "/dev/null", "codex-controller", "--json", *args,
                "codex-controller-unix", "--disabled=true", "codex-controller-stdio", "--disabled=false",
                "remote", "--exec", " ".join(json.dumps(arg) for arg in child)]

    def hierarchy(self):
        self.connected(self.child.stdout)
        bridge = self.only_child(self.child.pid, self.bridge)
        provider = self.only_child(bridge, self.provider)
        self.child.stdin.write(b"threads\n")
        response = self.read(kind="appserver")["payload"]
        self.assertEqual(response["result"]["wire"], "stdio-jsonl")
        return bridge, provider


class BridgeProcesses(BridgeFixture):
    def test_controller_reconnect_quit(self):
        self.launch(self.controller())
        first = self.hierarchy()
        self.child.stdin.write(b"reconnect\n")
        second = self.hierarchy()
        self.assertTrue(set(first).isdisjoint(second))
        for pid in first:
            self.assertFalse(Path(f"/proc/{pid}").exists())
        self.child.stdin.write(b"quit\n")
        self.assertEqual(self.child.wait(timeout=8), 0, self.diagnostics())
        for pid in second:
            self.assertFalse(Path(f"/proc/{pid}").exists())

    def test_controller_interactive_eof(self):
        self.launch(self.controller())
        ids = self.hierarchy()
        self.child.stdin.close()
        self.assertEqual(self.child.wait(timeout=8), 0, self.diagnostics())
        for pid in ids:
            self.assertFalse(Path(f"/proc/{pid}").exists())

    def test_controller_unexpected_exit(self):
        self.launch(self.controller())
        bridge, _ = self.hierarchy()
        os.kill(bridge, signal.SIGTERM)
        self.assertEqual(self.child.wait(timeout=8), 1, self.diagnostics())
        self.assertIn(b"private bridge", self.child.stdout.read())

    def test_controller_private_config(self):
        argv = self.controller()
        cfg = self.root / "private controller.conf"
        result = subprocess.run([argv[0], "--write-config", str(cfg), *argv[3:]], env=self.env, cwd=self.root,
                                capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("codex-controller-stdio.remote.exec", cfg.read_text())
        self.launch([argv[0], "--config-file", str(cfg)])
        self.hierarchy()
        self.child.stdin.write(b"quit\n")
        self.assertEqual(self.child.wait(timeout=8), 0, self.diagnostics())

    def test_command_line(self):
        self.launch(self.base + ["--log-level", "6"] + self.options)
        self.ready(self.child.stdout)
        self.exchange(self.child.stdin)
        self.child.stdin.close()
        self.stopped()
        self.assertIn(b"frontend disconnected", self.diagnostics())

    def test_configuration(self):
        defaults = self.inspect("-S")
        self.assertIn(b"#codex-bridge-stdio.disabled=true", defaults)
        self.assertIn(b"#codex-bridge.disabled=false", defaults)
        self.assertIn(b"#codex-bridge-stdio.local.input-fd=0", defaults)
        self.assertIn(b"#codex-bridge-stdio.local.output-fd=1", defaults)
        self.assertIn(b"codex-bridge-stdio", self.inspect("--command-line", *self.options))
        config = self.root / "bridge stdio.conf"
        self.inspect("--write-config", str(config), *self.options)
        self.assertIn("codex-bridge-stdio.disabled=false", config.read_text())
        self.launch([sys.argv[1], "--config-file", str(config)])
        self.ready(self.child.stdout)
        self.exchange(self.child.stdin)
        self.child.stdin.close()
        self.stopped()

    def test_broken_pipe(self):
        self.launch(self.base + self.options)
        self.ready(self.child.stdout)
        self.child.stdout.close()
        self.child.stdin.write(b'{"kind":"bridge.controller","action":"release"}\n')
        self.assertEqual(self.child.wait(timeout=5), 0, self.diagnostics())
        self.assertFalse(Path(f"/proc/{self.pid}").exists())

    def test_bridge_termination(self):
        self.launch(self.base + self.options)
        self.ready(self.child.stdout)
        self.child.terminate()
        self.stopped(256 - signal.SIGTERM)

    def test_final_delivery(self):
        for cursor in ("exit-eof", "exit-now", "exit-descendant", "exit-writer"):
            with self.subTest(order=cursor):
                self.launch(self.base + self.options)
                self.ready(self.child.stdout)
                self.child.stdin.write(json.dumps({"kind": "appserver", "payload": {
                    "jsonrpc": "2.0", "id": 13, "method": "thread/list", "params": {"cursor": cursor}
                }}).encode() + b"\n")
                self.assertEqual(self.read(kind="appserver")["payload"]["id"], 13)
                for _ in range(2):
                    self.assertEqual(self.read(kind="appserver")["payload"]["method"], "thread/name/updated")
                terminal = self.read(kind="appserver")["payload"]
                self.assertEqual(terminal["method"], "turn/completed")
                self.assertEqual(terminal["params"]["turn"], {"id": "last", "status": "completed"})
                self.stopped(1)
                self.assertIn(b"process exited status=23", self.diagnostics())
                self.assertIn(b"incomplete", self.diagnostics())

    def test_provider_failure(self):
        self.launch(self.base + self.options)
        self.ready(self.child.stdout)
        os.kill(self.pid, signal.SIGKILL)
        self.stopped(1)
        self.assertNotIn(b"app-server startup failed", self.diagnostics())
        self.assertNotIn(b"app-server initialize failed", self.diagnostics())

    def test_local_descriptors(self):
        for ownership in ("take", "borrow"):
            with self.subTest(ownership=ownership):
                self.attach_socket(ownership)

    def attach_socket(self, ownership):
        parent, child = socket.socketpair()
        with parent, child:
            fd = str(child.fileno())
            if ownership == "borrow":
                child.setblocking(False)
            self.launch(self.base + self.options + ["local", "--input-fd", fd, "--output-fd", fd, "--ownership", ownership],
                        pass_fds=(child.fileno(),))
            child.close()
            with parent.makefile("rwb", buffering=0) as stream:
                self.ready(stream)
                inherited = {os.readlink(item) for item in Path(f"/proc/{self.pid}/fd").iterdir()}
                self.assertNotIn(os.readlink(f"/proc/{self.child.pid}/fd/{fd}"), inherited)
                self.exchange(stream)
                parent.shutdown(socket.SHUT_WR)
                self.stopped()
            self.assertEqual(self.child.stdout.read(), b"")


class BridgeStdio(BridgeFixture):
    def test_controller_failed_exec(self):
        argv = self.controller()
        argv[-1] = str(self.root / "missing")
        self.launch(argv)
        self.assertEqual(self.child.wait(timeout=8), 1, self.diagnostics())
        self.assertIn(b"private bridge", self.child.stdout.read())

    @unittest.skipUnless(len(sys.argv) > 4 and sys.argv[4], "WebSocket support disabled")
    def test_external_provider(self):
        self.external("provider.sock")

    @unittest.skipUnless(len(sys.argv) > 4 and sys.argv[4], "WebSocket support disabled")
    def test_external_initialization_loss(self):
        self.external("retry.sock")

    def external(self, name):
        path = str(self.root / name)
        peer = subprocess.Popen([sys.argv[4], "unix", path, "--serve"], env=self.env, cwd=self.root,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
        self.addCleanup(self.close, peer)
        self.assertTrue(select.select([peer.stdout], [], [], 4)[0])
        self.assertEqual(peer.stdout.readline(), b"ready\n")
        options = ["codex", "--app-server-transport", "unix", "codex-bridge-app-server-unix",
                   "socket", "--reconnect=true", "--retry-timeout=0.1",
                   "remote", "--sun-path", path, *self.frontend]
        for _ in range(2):
            self.launch(self.base + options)
            self.connected(self.child.stdout)
            self.exchange(self.child.stdin, "Provider Unix WebSocket")
            self.child.stdin.close()
            self.assertEqual(self.child.wait(timeout=5), 0, self.diagnostics())
            self.assertIsNone(peer.poll())

    def test_independent_listener(self):
        self.launch(self.base + self.owned)
        path = str(self.runtime / "codex-bridge.sock")
        with socket.socket(socket.AF_UNIX) as first, socket.socket(socket.AF_UNIX) as second:
            deadline = time.monotonic() + 4
            error = first.connect_ex(path)
            while error in (errno.ENOENT, errno.ECONNREFUSED) and time.monotonic() < deadline and self.child.poll() is None:
                time.sleep(0.01)
                error = first.connect_ex(path)
            self.assertEqual(error, 0, self.diagnostics())

            with first.makefile("rwb", buffering=0) as controller:
                self.stream = controller
                self.read(kind="bridge.connection", role="controller")
                self.read(kind="bridge.provider", state="ready")
                second.connect(path)
                with second.makefile("rwb", buffering=0) as observer:
                    self.stream = observer
                    target = self.read(kind="bridge.connection", role="observer")["connectionId"]
                    controller.write(json.dumps({"kind": "bridge.controller", "action": "transfer",
                                                 "targetConnectionId": target}).encode() + b"\n")
                    self.read(kind="bridge.controller", controllerConnectionId=target)
                    self.exchange(observer)
        self.assertIsNone(self.child.poll())
        self.child.terminate()
        self.assertEqual(self.child.wait(timeout=5), 256 - signal.SIGTERM, self.diagnostics())

    def test_validation(self):
        for args, reason in ((self.command + ["--daemonize=true"] + self.options, b"foreground"),
                             (self.base + self.options + ["local", "--input-fd", "999999"], b"descriptor"),
                             (self.base + self.options + ["local", "--ownership", "borrow"], b"stdio listener failed"),
                             (self.base + self.options + ["local", "--output-fd", "2"], b"stderr")):
            with self.subTest(reason=reason):
                result = subprocess.run(args, cwd=self.root, env=self.env, input=b"", capture_output=True, timeout=5)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)
                self.assertNotIn(b"app-server spawned", result.stderr)
                self.assertEqual(result.stdout, b"")

    def test_missing_provider(self):
        self.provider.unlink()
        self.launch(self.base + self.options)
        self.assertEqual(self.child.wait(timeout=5), 1)

        # A failed exec can surface either at spawn or as child exit 127.
        diagnostics = self.diagnostics()
        if b"app-server spawned" in diagnostics:
            self.assertIn(b"app-server process exited status=127", diagnostics)
            self.assertIn(b"app-server initialize failed: app-server process exited", diagnostics)
        else:
            self.assertIn(b"unable to spawn app-server", diagnostics)
            self.assertIn(b"app-server startup failed", diagnostics)

        self.assertNotIn("ready", [json.loads(line).get("state") for line in self.child.stdout])

    def test_provider_exits_before_initialization(self):
        self.provider.unlink()
        self.provider.symlink_to("/bin/false")
        self.launch(self.base + self.options)
        self.assertEqual(self.child.wait(timeout=5), 1)
        self.assertIn(b"app-server initialize failed", self.diagnostics())
        self.assertIn(b"process exited status=1", self.diagnostics())
        self.assertNotIn("ready", [json.loads(line).get("state") for line in self.child.stdout])


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *sys.argv[5:]])
