"""Worker lifecycle against a separate TLS control plane, using disposable credentials."""

import hashlib
import json
import os
from pathlib import Path
import select
import ssl
import subprocess
import time
import urllib.error
import urllib.request

from kube32_under_test import cli_command, find_sim, free_port
from test_kube32_operations_sim import Simulator


class WorkerTrust(Simulator):
    token = "test-only-worker-credential"
    extra_args = ("--tls", "--token", token)
    node = "/api/v1/nodes/tls-worker"
    lease = "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/tls-worker"

    def setUp(self):
        super().setUp()
        self.home = Path(self.env["HOME"])
        self.cert = self.home / "data/kube32/tls/cert.der"
        if not self.cert.is_file():
            if b"[TLS] off: this build has no TLS" in Path(self.log.name).read_bytes():
                self.skipTest("simulator built without OpenSSL")
            self.fail("control plane did not persist its certificate")
        self.anchor = self.home / "board.pem"
        self.anchor.write_text(ssl.DER_cert_to_PEM_cert(self.cert.read_bytes()))
        self.worker_log = self.home / "worker.log"

    def launch(self, *args, url=None, **env):
        command = [find_sim(), "--role", "worker", "--node-name", "tls-worker", "--node-id", "7",
                   "--ipc-port", str(free_port()), "--pod-port", str(free_port()), "--lease-interval", "500",
                   "--node-ip", "127.0.0.1", "--data-dir", str(self.home / "worker"),
                   "--join", url or self.api.replace("http:", "https:"), *args]
        with self.worker_log.open("wb") as log:
            worker = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                      env=dict(self.env, KUBE32_API_TOKEN=self.token, **env))

        def stop():
            if worker.poll() is None:
                worker.kill()
                worker.wait(timeout=10)
        self.addCleanup(stop)
        return worker

    def request(self, path, body=None, method="GET"):
        req = urllib.request.Request(self.api.replace("http:", "https:") + path, method=method,
                                     headers={"Authorization": "Bearer " + self.token, "Content-Type": "application/json"},
                                     data=json.dumps(body).encode() if body is not None else None)
        try:
            with urllib.request.urlopen(req, context=self.tls, timeout=8) as response:
                return json.load(response)
        except urllib.error.HTTPError as error:
            if error.code != 404:
                raise
            error.close()
            return {}

    def until(self, test):
        end = time.monotonic() + 25
        while time.monotonic() < end:
            if test():
                return
            time.sleep(0.15)
        self.fail("worker did not converge: " + self.worker_log.read_text(errors="replace")[-1200:])

    def test_join_workload_and_graceful_leave(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        worker = self.launch("--api-ca", str(self.anchor))

        def ready(path):
            return any(c["type"] == "Ready" and c["status"] == "True"
                       for c in self.request(path).get("status", {}).get("conditions", []))

        self.until(lambda: ready(self.node) and self.request(self.lease))
        before = self.request(self.lease)["metadata"]["resourceVersion"]
        pods = "/api/v1/namespaces/default/pods"
        self.request(pods, {"metadata": {"name": "on-worker"}, "spec": {
            "nodeName": "tls-worker", "terminationGracePeriodSeconds": 0,
            "containers": [{"name": "echo", "image": "embedded/echo"}]}}, "POST")
        self.until(lambda: ready(pods + "/on-worker"))
        self.until(lambda: self.request(self.lease)["metadata"]["resourceVersion"] != before)
        self.request(pods + "/on-worker", method="DELETE")
        self.until(lambda: not self.request(pods + "/on-worker"))
        worker.terminate()
        self.assertEqual(worker.wait(timeout=30), 0)
        self.assertFalse(self.request(self.node))
        self.assertFalse(self.request(self.lease))
        self.assertNotIn(self.token, self.worker_log.read_text())

    def test_replaced_certificate_cannot_register_even_when_system_trusted(self):
        self.stop()
        self.cert.rename(self.home / "previous.der")
        self.start()
        current = self.home / "current.pem"
        current.write_text(ssl.DER_cert_to_PEM_cert(self.cert.read_bytes()))
        self.tls = ssl.create_default_context(cafile=str(current))
        worker = self.launch("--api-ca", str(self.anchor), SSL_CERT_FILE=str(current))
        self.until(lambda: self.worker_log.read_bytes().count(b"node registration failed") >= 2)
        self.assertEqual(self.worker_log.read_bytes().count(b"API certificate rejected"), 1)
        self.assertNotIn(self.token, self.worker_log.read_text())
        self.assertFalse(self.request(self.node))
        self.assertFalse(self.request(self.lease))
        self.assertIsNone(worker.poll())

    def test_explicit_tls_never_accepts_an_insecure_join(self):
        self.assertEqual(self.launch("--tls", url="auto").wait(timeout=10), 2)
        for endpoint, ca in ((self.api, self.anchor), ("https://127.0.0.1:65536", self.anchor),
                             ("https://127.0.0.1:6443/path", self.anchor), (None, self.home / "missing.crt")):
            with self.subTest(endpoint=endpoint):
                worker = self.launch("--api-ca", str(ca), url=endpoint)
                self.assertEqual(worker.wait(timeout=10), 2)
                self.assertNotIn(self.token, self.worker_log.read_text())

    def test_console_certificate_exchange(self):
        pem = self.anchor.read_bytes()
        path = self.home / "usb.pem"
        digest = hashlib.sha256(self.cert.read_bytes()).hexdigest()

        def exchange(option, command, reply, success=True):
            master, slave = os.openpty()
            try:
                cmd = [*cli_command(), "console", "--port", os.ttyname(slave), option, str(path)]
                with subprocess.Popen(cmd, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
                    try:
                        data = b""
                        while len(data) < len(command) and select.select([master], [], [], 5)[0]:
                            data += os.read(master, 4096)
                        self.assertEqual(data, command)
                        os.write(master, reply)
                        stdout, stderr = child.communicate(timeout=12)
                        self.assertEqual(child.returncode == 0, success, (stdout, stderr))
                        if success:
                            self.assertIn(digest.encode(), stdout)
                    finally:
                        if child.poll() is None:
                            child.kill()
            finally:
                os.close(master)
                os.close(slave)

        reply = b"boot log\r\n" + b"".join(b"K32_CERT " + line + b"\r\n" for line in pem.splitlines()) + b"K32_OK cert\r\n"
        exchange("--export-ca", b"K32_CMD:CERT\n", reply)
        self.assertEqual(path.read_bytes(), pem)
        command = b"K32_CMD:APICA:%d\n" % len(pem) + pem
        exchange("--api-ca", command, b"K32_OK API trust stored, rebooting\n")
        exchange("--api-ca", command, b"K32_ERR APICA is for workers\n", success=False)
        path.write_bytes(b"keep me")
        exchange("--export-ca", b"K32_CMD:CERT\n", reply, success=False)
        self.assertEqual(path.read_bytes(), b"keep me")

    def test_console_rejects_keys_and_extra_data_before_opening_device(self):
        from kube32 import console
        pem = self.anchor.read_bytes()
        for data in (b"", b"not a certificate", pem + b"-----BEGIN PRIVATE KEY-----\n", pem + pem,
                     pem + b"\nK32_CMD:TOKEN:unexpected\n", b" " * 4096 + pem):
            self.anchor.write_bytes(data)
            with self.assertRaises(ValueError):
                console.api_certificate(str(self.home / "no-serial-port"), install=self.anchor)
