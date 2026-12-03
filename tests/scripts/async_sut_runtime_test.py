#!/usr/bin/env python3
"""Exercise async SUT discovery, transport selection, and process shutdown."""

import argparse
import json
import os
import signal
import socket
import subprocess
import time
import unittest
import urllib.error
import urllib.request


def listener_port():
    for _ in range(100):
        with socket.socket() as http, socket.socket() as grpc:
            http.bind(("127.0.0.1", 0))
            port = http.getsockname()[1]
            if port == 65535:
                continue
            try:
                grpc.bind(("127.0.0.1", port + 1))
            except OSError:
                continue
            return port
    raise RuntimeError("Could not allocate adjacent SUT listener ports")


class AsyncSutRuntimeTest(unittest.TestCase):
    sut: str

    def test_rejects_invalid_transport_lists(self):
        for selection in ("unknown", "", "grpc,"):
            with self.subTest(transports=selection):
                env = dict(os.environ, A2A_TCK_STORE_BACKEND="inmemory", A2A_TCK_TRANSPORTS=selection)
                result = subprocess.run([self.sut], env=env, capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Async SUT transport selection", result.stderr)

    def test_serves_discovery_and_dispatches_both_http_bindings(self):
        port = listener_port()
        env = dict(os.environ, A2A_TCK_STORE_BACKEND="inmemory", A2A_TCK_TRANSPORTS="grpc,jsonrpc,http_json")
        with subprocess.Popen([self.sut, f"127.0.0.1:{port}"], env=env,
                              stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
                              creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0) as process:
            try:
                self.check_endpoints(process, port)
            finally:
                if os.name == "nt":
                    process.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    process.terminate()
                try:
                    _, errors = process.communicate(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.communicate()
                    self.fail("Async SUT failed to shut down")
            self.assertEqual(process.returncode, 0, errors)

    def check_endpoints(self, process, port):
        base = f"http://127.0.0.1:{port}"
        deadline = time.monotonic() + 15
        while True:
            try:
                with urllib.request.urlopen(base + "/.well-known/agent-card.json", timeout=1) as response:
                    card = json.load(response)
                    self.assertIn("max-age", response.headers["Cache-Control"])
                break
            except (OSError, urllib.error.URLError):
                if process.poll() is not None or time.monotonic() >= deadline:
                    self.fail("Async SUT did not become ready")
                time.sleep(0.05)
        interfaces = {entry["protocolBinding"]: entry for entry in card["supportedInterfaces"]}
        self.assertEqual(set(interfaces), {"GRPC", "JSONRPC", "HTTP+JSON"})
        self.assertEqual(interfaces["GRPC"]["url"], f"127.0.0.1:{port + 1}")
        self.assertTrue(card["capabilities"].get("streaming", False))
        headers = {"A2A-Version": "1.0", "A2A-Extensions": "urn:a2a:tck:required-extension"}
        request = urllib.request.Request(interfaces["HTTP+JSON"]["url"] + "/tasks/absent", headers=headers)
        with self.assertRaises(urllib.error.HTTPError) as raised:
            urllib.request.urlopen(request, timeout=1)
        with raised.exception as response:
            self.assertEqual(response.code, 404)
            self.assertEqual(json.load(response)["error"]["details"][0]["reason"], "TASK_NOT_FOUND")

        rpc = {"jsonrpc": "2.0", "method": "GetTask", "id": 1, "params": {"id": "absent"}}
        request = urllib.request.Request(
            interfaces["JSONRPC"]["url"],
            data=json.dumps(rpc).encode(),
            headers={**headers, "Content-Type": "application/json"},
        )
        with urllib.request.urlopen(request, timeout=1) as response:
            reply = json.load(response)
        self.assertEqual(reply["id"], rpc["id"])
        self.assertEqual(reply["error"]["code"], -32001)

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--sut", required=True)
    args = parser.parse_args()
    AsyncSutRuntimeTest.sut = args.sut
    unittest.main(argv=[__file__])
