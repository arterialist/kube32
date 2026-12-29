"""Small replies, interrupted chunked transfers and local Kubelet probes."""

import base64
import http.client
import json

from test_kube32_cli import ALLOC, I32, wasm_module
from test_kube32_operations_sim import Simulator


def responder(length, fault, buffered_tail=False):
    # Begin a 200, add a header from the GET request block, then echo
    # bytes from linear memory. No toolchain required to run these tests.
    imports = [("env", "k32_resp_begin", ([I32] * 3, [])),
               ("env", "k32_resp_header", ([I32] * 4, [])),
               ("env", "k32_resp_write", ([I32] * 2, [I32])),
               ("env", "k32_resp_end", ([], []))]
    body = b"\x41\xc8\x01\x41\x00\x41\x00\x10\x00"  # begin(200, 0, 0)
    body += b"\x20\x00\x41\x03\x20\x00\x41\x03\x10\x01"  # header("GET", "GET")
    body += b"\x20\x00\x41" + length + b"\x10\x02\x1a"  # write(ptr, length)
    if buffered_tail:
        body += b"\x20\x00\x41\x03\x10\x02\x1a"  # a separate write(ptr, 3) buffers "GET"
    if fault == "trap":
        body += b"\x00"  # unreachable
    if fault == "bounds":
        # A guest that ignores the write error and ends a partial reply.
        body += b"\x41\x7f\x41\x08\x10\x02\x1a"  # write(-1, 8)
    body += b"\x10\x03\x41\xc8\x01\x0b"  # end(), return 200
    return wasm_module(imports, [ALLOC, ("k32_handle", ([I32, I32], [I32]), body)])


class Responses(Simulator):
    def start_pod(self, name, length=b"\x05", fault="trap", probe=False, buffered_tail=False):
        code = responder(length, fault, buffered_tail)
        container = {"name": "app", "image": "inline/app", "resources": {"limits": {"memory": "16Ki"}}}
        if probe:
            container["livenessProbe"] = {"httpGet": {"port": 8080, "path": "/health"},
                                          "periodSeconds": 1, "failureThreshold": 1}
        pod = {"kind": "Pod", "apiVersion": "v1",
               "metadata": {"name": name, "annotations": {"kube32.io/wasm-base64": base64.b64encode(code).decode()}},
               "spec": {"restartPolicy": "Never", "containers": [container]}}
        self.kubectl("create", "-f", "-", body=pod)
        if not probe:
            self.kubectl("wait", "--for=condition=Ready", "pod/" + name, "--timeout=15s")

    def reply(self, name, method="GET", data=None):
        conn = http.client.HTTPConnection("127.0.0.1", self.pod_port, timeout=6)
        self.addCleanup(conn.close)
        conn.request(method, "/test", body=data, headers={"X-Kube32-Pod": "default/" + name})
        return conn.getresponse()

    def test_small_echo(self):
        for limit, room in ((4, 128), (8, 3072), (16, 8700), (32, 16000)):
            name = "echo-" + str(limit)
            pod = {"kind": "Pod", "apiVersion": "v1", "metadata": {"name": name}, "spec": {"containers": [{
                "name": "echo", "image": "embedded/echo", "resources": {"limits": {"memory": f"{limit}Ki"}}}]}}
            self.kubectl("create", "-f", "-", body=pod)
            self.kubectl("wait", "--for=condition=Ready", "pod/" + name, "--timeout=15s")
            with self.reply(name, "POST", b"x" * room) as reply:
                self.assertEqual(reply.status, 200)
                self.assertEqual(json.load(reply)["requests"], 1)
            if limit < 32:
                with self.reply(name, "POST", b"x" * (limit * 1024 - 512)) as reply:
                    self.assertEqual(reply.status, 413)
                    self.assertEqual(json.load(reply)["error"], "too_large")
            with self.reply(name) as reply:
                self.assertEqual(reply.status, 200)
                self.assertEqual(json.load(reply)["requests"], 2)

    def test_buffered_trap(self):
        self.start_pod("short")
        with self.reply("short") as reply:
            self.assertEqual(reply.status, 500)
            self.assertIsNone(reply.getheader("GET"))
            self.assertEqual(json.load(reply)["error"], "pod_failure")

    def test_invalid_write(self):
        self.start_pod("bad-write", fault="bounds")
        for method in ("GET", "HEAD"):
            with self.reply("bad-write", method) as reply:
                self.assertEqual(reply.status, 500)
                self.assertIsNone(reply.getheader("GET"))
                if method == "HEAD":
                    self.assertEqual(reply.read(), b"")
                else:
                    self.assertEqual(json.load(reply)["error"], "pod_failure")

    def test_committed_stream(self):
        # A single large write bypasses the staging buffer. A trap must
        # discard the next small write and omit the terminating chunk.
        self.start_pod("stream", length=b"\xc0\x3e", buffered_tail=True)
        with self.reply("stream") as reply:
            self.assertEqual(reply.status, 200)
            self.assertEqual(reply.getheader("GET"), "GET")
            with self.assertRaises(http.client.IncompleteRead) as error:
                reply.read()
            self.assertTrue(error.exception.partial.startswith(b"GET /test"))
            self.assertEqual(len(error.exception.partial), 8000)
        self.start_pod("complete", length=b"\xc0\x3e", buffered_tail=True, fault=None)
        with self.reply("complete") as reply:
            self.assertEqual(reply.status, 200)
            body = reply.read()
            self.assertEqual(len(body), 8003)
            self.assertEqual(body[-3:], b"GET")

    def test_failed_probe(self):
        self.start_pod("broken", fault="bounds", probe=True)
        self.kubectl("wait", "--for=jsonpath={.status.phase}=Failed", "pod/broken", "--timeout=15s")
        status = json.loads(self.kubectl("get", "pod/broken", "-o", "json"))["status"]
        self.assertEqual(status["containerStatuses"][0]["state"]["terminated"]["reason"], "LivenessProbeFailed")
