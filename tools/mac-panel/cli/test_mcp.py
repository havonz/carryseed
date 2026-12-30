#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Checks the `carryseed` command's MCP server (main.swift) against a stand-in for the app's
control service: both eras of the protocol, tool calls, pictures and errors.

    tools/mac-panel/cli/test_mcp.py [path to carryseed]   (built from main.swift if not given)
"""
import base64
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
BINARY = None
META = {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                  "io.modelcontextprotocol/clientCapabilities": {}}}


class Service(threading.Thread):
    """Answers as ControlService.swift does: a line of JSON for a line of JSON."""

    def __init__(self, path):
        super().__init__(daemon=True)
        self.requests = []
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.bind(path)
        self.server.listen(4)

    def run(self):
        while True:
            try:
                client, _ = self.server.accept()
            except OSError:
                return
            with client, client.makefile("rwb") as stream:
                for line in stream:
                    request = json.loads(line)
                    self.requests.append(request)
                    op = request.get("op")
                    if op == "screen":
                        answer = {"ok": True, "frame": 7, "width": 2, "height": 3, "mime": "image/jpeg",
                                  "image": base64.b64encode(b"picture").decode(),
                                  "texts": [{"text": "Settings", "x": 1, "y": 2, "w": 1, "h": 1}]}
                    elif op == "tap":
                        answer = {"ok": False, "error": "The screen changed there since frame 3"}
                    else:
                        answer = {"ok": True, "devices": []}
                    stream.write(json.dumps(answer).encode() + b"\n")
                    stream.flush()


class MCP(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        cls.path = os.path.join(cls.dir.name, "c.sock")
        cls.service = Service(cls.path)
        cls.service.start()

    def setUp(self):
        self.process = subprocess.Popen([BINARY, "mcp"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
                                        env=dict(os.environ, CARRYSEED_CONTROL_SOCKET=self.path))
        self.id = 0

    def tearDown(self):
        self.process.stdin.close()
        self.assertEqual(self.process.wait(timeout=5), 0)  # it ends when its input does
        self.process.stdout.close()

    def send(self, message):
        self.process.stdin.write(json.dumps(message) + "\n")
        self.process.stdin.flush()

    def rpc(self, method, params=None):
        self.id += 1
        message = {"jsonrpc": "2.0", "id": self.id, "method": method}
        if params is not None:
            message["params"] = params
        self.send(message)
        answer = json.loads(self.process.stdout.readline())
        self.assertEqual(answer["id"], self.id)
        return answer

    def test_legacy_handshake(self):
        result = self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                         "clientInfo": {"name": "t", "version": "1"}})["result"]
        self.assertEqual(result["protocolVersion"], "2025-06-18")
        self.assertIn("tools", result["capabilities"])
        self.assertEqual(result["serverInfo"]["name"], "carryseed")
        self.send({"jsonrpc": "2.0", "method": "notifications/initialized"})  # no answer to a notification
        self.assertEqual(self.rpc("ping")["result"], {})
        listed = self.rpc("tools/list")["result"]
        self.assertEqual(sorted(listed), ["tools"])
        names = [tool["name"] for tool in listed["tools"]]
        legacy = ["devices", "screen", "tap", "press", "swipe", "drag", "type", "key", "open",
                  "rotate", "start", "stop", "install", "apps", "wait"]
        self.assertEqual([name for name in names if name in legacy], legacy)
        self.assertEqual(len(names), len(set(names)))
        for tool in listed["tools"]:
            self.assertEqual(tool["inputSchema"]["type"], "object")
            self.assertTrue(set(tool["inputSchema"]["required"]) <= set(tool["inputSchema"]["properties"]))
        looking = {t["name"] for t in listed["tools"] if t["annotations"]["readOnlyHint"]}
        self.assertEqual(looking, {"devices", "screen", "apps", "wait", "stacks", "crash",
                                   "views", "classes", "log"})

    def test_an_unknown_legacy_version_gets_one_we_speak(self):
        result = self.rpc("initialize", {"protocolVersion": "1999-01-01", "capabilities": {}})["result"]
        self.assertEqual(result["protocolVersion"], "2025-11-25")

    def test_without_a_handshake(self):
        found = self.rpc("server/discover", META)["result"]
        self.assertEqual(found["resultType"], "complete")
        self.assertEqual(found["supportedVersions"], ["2026-07-28"])
        self.assertIn("tools", found["capabilities"])
        self.assertEqual(found["_meta"]["io.modelcontextprotocol/serverInfo"]["name"], "carryseed")
        listed = self.rpc("tools/list", META)["result"]
        self.assertEqual(listed["resultType"], "complete")
        self.assertIn("ttlMs", listed)
        self.assertEqual(listed["cacheScope"], "public")
        called = self.rpc("tools/call", dict(META, name="devices", arguments={}))["result"]
        self.assertEqual(called["resultType"], "complete")
        self.assertFalse(called["isError"])

    def test_a_version_we_do_not_speak(self):
        meta = {"_meta": {"io.modelcontextprotocol/protocolVersion": "2030-01-01",
                          "io.modelcontextprotocol/clientCapabilities": {}}}
        error = self.rpc("tools/list", meta)["error"]
        self.assertEqual(error["code"], -32022)
        self.assertEqual(error["data"]["requested"], "2030-01-01")
        self.assertIn("2026-07-28", error["data"]["supported"])

    def test_screen_is_a_picture_and_text(self):
        result = self.rpc("tools/call", {"name": "screen", "arguments": {"device": "A"}})["result"]
        self.assertEqual(self.service.requests[-1], {"op": "screen", "device": "A"})
        image, text = result["content"]
        self.assertEqual((image["type"], image["mimeType"]), ("image", "image/jpeg"))
        self.assertEqual(base64.b64decode(image["data"]), b"picture")
        said = json.loads(text["text"])
        self.assertEqual(said["frame"], 7)
        self.assertEqual(said["texts"][0]["text"], "Settings")
        self.assertNotIn("image", said)
        self.assertNotIn("ok", said)

    def test_a_refused_action_is_a_tool_error(self):
        result = self.rpc("tools/call", {"name": "tap", "arguments": {"x": 1, "y": 2, "frame": 3}})["result"]
        self.assertTrue(result["isError"])
        self.assertIn("changed", result["content"][0]["text"])

    def test_protocol_errors(self):
        self.assertEqual(self.rpc("tools/call", {"name": "nope"})["error"]["code"], -32602)
        self.assertEqual(self.rpc("resources/list")["error"]["code"], -32601)
        self.send("not json")
        self.process.stdin.flush()
        self.assertEqual(json.loads(self.process.stdout.readline())["error"]["code"], -32700)

    def test_without_the_app(self):
        process = subprocess.run([BINARY, "devices"], capture_output=True, text=True,
                                 env=dict(os.environ, CARRYSEED_CONTROL_SOCKET=self.path + ".none"))
        self.assertEqual(process.returncode, 1)
        self.assertIn("Settings > Agents", process.stderr)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        BINARY = os.path.abspath(sys.argv.pop(1))
    else:
        built = tempfile.TemporaryDirectory()
        BINARY = os.path.join(built.name, "carryseed")
        subprocess.run(["swiftc", "-O", *(os.path.join(HERE, name) for name in
                                        ("main.swift", "TweakProject.swift", "AppProject.swift")),
                        "-o", BINARY], check=True)
    unittest.main()
