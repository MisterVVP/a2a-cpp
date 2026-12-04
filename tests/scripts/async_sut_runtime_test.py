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
from http import HTTPStatus

LOOPBACK = "127.0.0.1"
MAX_TCP_PORT = 65535
PORT_ALLOCATION_ATTEMPTS = 100
PROCESS_TIMEOUT_SECONDS = 10
READINESS_TIMEOUT_SECONDS = 15
REQUEST_TIMEOUT_SECONDS = 1
READINESS_POLL_SECONDS = 0.05
IN_MEMORY_STORE = "inmemory"
TRANSPORTS = "grpc,jsonrpc,http_json"
GRPC_BINDING = "GRPC"
JSON_RPC_BINDING = "JSONRPC"
HTTP_JSON_BINDING = "HTTP+JSON"
AGENT_CARD_PATH = "/.well-known/agent-card.json"
PROTOCOL_VERSION = "1.0"
REQUIRED_EXTENSION = "urn:a2a:tck:required-extension"
JSON_RPC_VERSION = "2.0"
JSON_MEDIA_TYPE = "application/json"
GET_TASK_METHOD = "GetTask"
MISSING_TASK_ID = "absent"
TASK_NOT_FOUND_REASON = "TASK_NOT_FOUND"
TASK_NOT_FOUND_RPC_CODE = -32001
RPC_REQUEST_ID = 1


def listener_port():
    for _ in range(PORT_ALLOCATION_ATTEMPTS):
        with socket.socket() as http, socket.socket() as grpc:
            http.bind((LOOPBACK, 0))
            port = http.getsockname()[1]
            if port == MAX_TCP_PORT:
                continue
            try:
                grpc.bind((LOOPBACK, port + 1))
            except OSError:
                continue
            return port
    raise RuntimeError("Could not allocate adjacent SUT listener ports")


class AsyncSutRuntimeTest(unittest.TestCase):
    sut: str

    def test_rejects_invalid_transport_lists(self):
        for selection in ("unknown", "", "grpc,"):
            with self.subTest(transports=selection):
                env = dict(os.environ, A2A_TCK_STORE_BACKEND=IN_MEMORY_STORE, A2A_TCK_TRANSPORTS=selection)
                result = subprocess.run(
                    [self.sut], env=env, capture_output=True, text=True, timeout=PROCESS_TIMEOUT_SECONDS
                )
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Async SUT transport selection", result.stderr)

    def test_serves_discovery_and_dispatches_both_http_bindings(self):
        port = listener_port()
        env = dict(os.environ, A2A_TCK_STORE_BACKEND=IN_MEMORY_STORE, A2A_TCK_TRANSPORTS=TRANSPORTS)
        with subprocess.Popen(
            [self.sut, f"{LOOPBACK}:{port}"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            creationflags=subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0,
        ) as process:
            try:
                self.check_endpoints(process, port)
            finally:
                if os.name == "nt":
                    process.send_signal(signal.CTRL_BREAK_EVENT)
                else:
                    process.terminate()
                try:
                    _, errors = process.communicate(timeout=PROCESS_TIMEOUT_SECONDS)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.communicate()
                    self.fail("Async SUT failed to shut down")
            self.assertEqual(process.returncode, 0, errors)

    def check_endpoints(self, process, port):
        card_url = f"http://{LOOPBACK}:{port}{AGENT_CARD_PATH}"
        deadline = time.monotonic() + READINESS_TIMEOUT_SECONDS
        while True:
            try:
                with urllib.request.urlopen(card_url, timeout=REQUEST_TIMEOUT_SECONDS) as response:
                    card = json.load(response)
                    self.assertIn("max-age", response.headers["Cache-Control"])
                break
            except OSError:
                if process.poll() is not None or time.monotonic() >= deadline:
                    self.fail("Async SUT did not become ready")
                time.sleep(READINESS_POLL_SECONDS)
        interfaces = {entry["protocolBinding"]: entry for entry in card["supportedInterfaces"]}
        self.assertEqual(set(interfaces), {GRPC_BINDING, JSON_RPC_BINDING, HTTP_JSON_BINDING})
        self.assertEqual(interfaces[GRPC_BINDING]["url"], f"{LOOPBACK}:{port + 1}")
        self.assertTrue(card["capabilities"].get("streaming", False))
        headers = {"A2A-Version": PROTOCOL_VERSION, "A2A-Extensions": REQUIRED_EXTENSION}
        request = urllib.request.Request(f"{interfaces[HTTP_JSON_BINDING]['url']}/tasks/{MISSING_TASK_ID}", headers=headers)
        with self.assertRaises(urllib.error.HTTPError) as raised:
            urllib.request.urlopen(request, timeout=REQUEST_TIMEOUT_SECONDS)
        with raised.exception as response:
            self.assertEqual(response.code, HTTPStatus.NOT_FOUND)
            self.assertEqual(json.load(response)["error"]["details"][0]["reason"], TASK_NOT_FOUND_REASON)

        rpc = {
            "jsonrpc": JSON_RPC_VERSION,
            "method": GET_TASK_METHOD,
            "id": RPC_REQUEST_ID,
            "params": {"id": MISSING_TASK_ID},
        }
        request = urllib.request.Request(
            interfaces[JSON_RPC_BINDING]["url"],
            data=json.dumps(rpc).encode(),
            headers={**headers, "Content-Type": JSON_MEDIA_TYPE},
        )
        with urllib.request.urlopen(request, timeout=REQUEST_TIMEOUT_SECONDS) as response:
            reply = json.load(response)
        self.assertEqual(reply["id"], RPC_REQUEST_ID)
        self.assertEqual(reply["error"]["code"], TASK_NOT_FOUND_RPC_CODE)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--sut", required=True)
    args = parser.parse_args()
    AsyncSutRuntimeTest.sut = args.sut
    unittest.main(argv=[__file__])
