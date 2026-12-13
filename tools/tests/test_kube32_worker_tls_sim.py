"""Worker lifecycle against a separate TLS control plane, using disposable credentials."""

import base64
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import ssl
import subprocess
import time
import urllib.error
import urllib.request

from kube32_under_test import REPO, cli_command, find_sim, free_port
from test_kube32_operations_sim import Simulator


class WorkerTrust(Simulator):
    requires_kubectl = False
    token = "test-only-worker-credential"
    extra_args = ("--tls", "--token", token)
    node = "/api/v1/nodes/tls-worker"
    lease = "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases/tls-worker"
    credentials = "/apis/kube32.io/v1/workercredentials"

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

    def launch(self, *args, url=None, name="tls-worker", node_id=7, credential=None, **env):
        command = [find_sim(), "--role", "worker", "--node-name", name, "--node-id", str(node_id),
                   "--ipc-port", str(free_port()), "--pod-port", "0", "--lease-interval", "500",
                   "--node-ip", "127.0.0.1", "--data-dir", str(self.home / name),
                   "--join", url or self.api.replace("http:", "https:"), *args]
        log_file = self.worker_log if name == "tls-worker" else self.home / (name + ".log")
        with log_file.open("wb") as log:
            worker = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT,
                                      env=dict(self.env, KUBE32_API_TOKEN=credential or self.token, **env))

        def stop():
            if worker.poll() is None:
                worker.kill()
                worker.wait(timeout=10)
        self.addCleanup(stop)
        return worker

    def request(self, path, body=None, method="GET", credential=None):
        content = "application/merge-patch+json" if method == "PATCH" else "application/json"
        req = urllib.request.Request(self.api.replace("http:", "https:") + path, method=method,
                                     headers={"Authorization": "Bearer " + (credential or self.token), "Content-Type": content},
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
        saves = "/apis/kube32.io/v1/namespaces/default/checkpoints"
        self.request(saves, {"metadata": {"name": "secure-save"}, "spec": {
            "podName": "on-worker", "action": "Save"}}, "POST")
        saved = saves + "/secure-save"
        self.until(lambda: self.request(saved).get("status", {}).get("phase") in ("Saved", "Failed"))
        status = self.request(saved)["status"]
        self.assertEqual(status["phase"], "Saved", status)
        self.assertGreater(status["sizeBytes"], 0)
        self.assertEqual(len(status["snapshotSha256"]), 64)
        self.request(pods + "/on-worker", method="DELETE")
        self.until(lambda: not self.request(pods + "/on-worker"))
        worker.terminate()
        self.assertEqual(worker.wait(timeout=30), 0)
        self.assertFalse(self.request(self.node))
        self.assertFalse(self.request(self.lease))
        self.assertNotIn(self.token, self.worker_log.read_text())

    def test_authenticated_node_proxy_requires_the_registered_certificate(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        key = "kube32.io/kubelet-ca"
        first = self.launch("--api-ca", str(self.anchor))
        self.until(lambda: self.request(self.lease))
        node = self.request(self.node)
        cert = node["metadata"]["annotations"][key]
        self.assertNotEqual(cert, self.anchor.read_text())
        self.assertNotIn("PRIVATE", cert)
        port = node["status"]["daemonEndpoints"]["kubeletEndpoint"]["Port"]
        self.assertGreater(port, 0)
        proxy = self.node + "/proxy"
        self.assertIn("stores", self.request(proxy + "/blobs"))
        for endpoint in ("/blobs", "/storage/", "/checkpoint/default/echo/echo", "/thaw/default/echo/echo"):
            with self.assertRaises(urllib.error.HTTPError) as caught:
                urllib.request.urlopen(f"http://127.0.0.1:{port}{endpoint}", timeout=5)
            self.assertEqual(caught.exception.code, 403)
            caught.exception.close()
        # A worker reboot must update the port and certificate together on
        # the existing Node. Requests using the previous identity fail.
        first.kill()
        first.wait(timeout=10)
        self.launch("--api-ca", str(self.anchor))
        self.until(lambda: self.request(self.node)["metadata"]["annotations"].get(key) != cert)
        replacement = self.request(self.node)
        self.assertEqual(replacement["metadata"]["uid"], node["metadata"]["uid"])
        fresh = replacement["metadata"]["annotations"][key]
        self.assertIn("entries", self.request(proxy + "/storage/"))
        for bad, code in ((cert, 502), ("invalid", 503)):
            self.request(self.node, {"metadata": {"annotations": {key: bad}}}, "PATCH")
            with self.assertRaises(urllib.error.HTTPError) as caught:
                self.request(proxy + "/blobs")
            self.assertEqual(caught.exception.code, code)
            caught.exception.close()
        self.request(self.node, {"metadata": {"annotations": {key: fresh}}}, "PATCH")
        self.assertIn("stores", self.request(proxy + "/blobs"))

    def enroll(self, name):
        result = self.request(self.credentials, {"metadata": {"name": name}}, "POST")
        return result["status"]["token"]

    def refused(self, code, *args, **kwargs):
        with self.assertRaises(urllib.error.HTTPError) as raised:
            self.request(*args, **kwargs)
        with raised.exception as error:
            self.assertEqual(error.code, code)

    def context(self, **overrides):
        if not shutil.which("kubectl"):
            self.skipTest("requires kubectl")
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        cluster = {"server": self.api.replace("http:", "https:"), "tls-server-name": "kube32-apiserver",
                   "certificate-authority": str(self.anchor)}
        cluster.update(overrides)
        config = Path(self.env["KUBECONFIG"])
        config.touch(mode=0o600)
        config.write_text(json.dumps({
            "apiVersion": "v1", "kind": "Config", "current-context": "test",
            "clusters": [{"name": "lab", "cluster": cluster}],
            "users": [{"name": "operator", "user": {"token": self.token}}],
            "contexts": [{"name": "test", "context": {"cluster": "lab", "user": "operator"}}],
        }))

    def operator(self, *args, success=True):
        proc = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20, env=self.env)
        output = proc.stdout + proc.stderr
        self.assertFalse(any(marker in output for marker in (b"k32w1.", b"k32p1.", b"verifier", self.token.encode())))
        self.assertEqual(proc.returncode == 0, success, output)
        return output

    def test_worker_enrollment_rotation_and_revocation(self):
        self.context()
        cmd = [*cli_command(), "worker", "enroll", "tls-worker"]
        initial, rotated = self.home / "first", self.home / "new"
        self.operator(*cmd, "--output", initial, "--server", self.api, success=False)
        self.context(**{"insecure-skip-tls-verify": True})
        self.operator(*cmd, "--output", initial, success=False)
        self.assertFalse(initial.exists())
        self.context()
        self.assertFalse(self.request(self.credentials)["items"])
        self.operator(*cmd, "--context", "test", "--output", initial)
        self.assertEqual(initial.stat().st_mode & 0o777, 0o600)
        token = initial.read_text().strip()
        self.assertTrue(token.startswith("k32w1.tls-worker."))
        self.operator(*cmd, "--output", rotated, success=False)
        self.assertFalse(rotated.exists())
        self.operator(*cmd, "--output", initial, "--rotate", success=False)
        self.assertTrue(token == initial.read_text().strip())
        self.assertIn(b"tls-worker", self.operator("kubectl", "get", "workercredentials", "-o", "json"))
        self.assertNotIn(b"status", self.operator("kubectl", "get", "workercredential", "tls-worker", "-o", "json"))
        path = self.credentials + "/tls-worker"
        old = self.request(path)
        first = self.launch("--api-ca", str(self.anchor), "--token-file", str(initial))
        self.until(lambda: self.request(self.lease))
        node = self.request(self.node)
        marker = "kube32.io/worker-credential"
        old_binding = node["metadata"]["annotations"][marker]
        self.assertEqual(old_binding, old["metadata"]["uid"] + "/" + old["metadata"]["resourceVersion"])
        self.assertIn("stores", self.request(self.node + "/proxy/blobs"))
        self.operator(*cmd, "--output", rotated, "--rotate")
        self.refused(409, path, old, "PUT")
        self.refused(401, self.node, credential=token)
        self.refused(503, self.node + "/proxy/blobs")
        self.assertFalse(token == rotated.read_text().strip())
        self.assertFalse(token in self.worker_log.read_text())
        first.kill()
        first.wait(timeout=10)
        # A hard stop between issuing and installing the replacement must
        # not let the previous holder reconnect or accept proxy requests.
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.context()
        self.refused(401, self.node, credential=token)
        self.refused(503, self.node + "/proxy/blobs")
        self.request(self.node, {"spec": {"unschedulable": True}, "metadata": {"labels": {"rack": "kl"}}}, "PATCH")
        second = self.launch("--api-ca", str(self.anchor), "--token-file", str(rotated))
        self.until(lambda: self.request(self.node)["metadata"]["annotations"].get(marker) != old_binding)
        self.assertIn("stores", self.request(self.node + "/proxy/blobs"))
        second.terminate()
        self.assertEqual(second.wait(timeout=15), 0)
        stopped = self.request(self.node)
        self.assertTrue(stopped["spec"]["unschedulable"])
        self.assertEqual(stopped["metadata"]["labels"]["rack"], "kl")
        self.assertTrue(any(c["type"] == "Ready" and c["status"] == "False" for c in stopped["status"]["conditions"]))
        self.operator("kubectl", "delete", "workercredential", "tls-worker")
        self.refused(401, self.node, credential=rotated.read_text().strip())
        self.refused(503, self.node + "/proxy/blobs")
        self.assertFalse(rotated.read_text().strip() in self.worker_log.read_text())
        self.assertNotIn(self.token, self.worker_log.read_text())

    def test_scoped_worker_rejects_wrong_token_file_and_identity(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        token = self.enroll("tls-worker")
        private = self.home / "worker.token"
        args = ("--token-file", str(private))
        self.assertEqual(self.launch(*args).wait(timeout=10), 2)
        for data in (b"", b"a" * 15, b"b" * 129, b"token contains spaces", b"x" * 19 + b"\x00",
                     token.encode() + b"\nextra"):
            private.write_bytes(data)
            self.assertEqual(self.launch(*args).wait(timeout=10), 2)
        private.write_bytes(token.encode() + b"\r\n")
        self.assertEqual(self.launch(*args, "--token", self.token).wait(timeout=10), 2)
        self.assertEqual(self.launch(*args, name="other").wait(timeout=10), 2)
        self.assertEqual(self.launch(*args, "--role", "standalone").wait(timeout=10), 2)
        self.assertEqual(self.launch(*args, url=self.api).wait(timeout=10), 2)
        self.assertFalse(token in self.worker_log.read_text())
        self.launch(*args, "--api-ca", str(self.anchor))
        self.until(lambda: self.request(self.lease))

    def test_usb_provisioning_checks_identity_before_issue(self):
        self.context()
        fingerprint = hashlib.sha256(self.anchor.read_bytes()).hexdigest()

        def provision(role="worker", name="tls-worker", digest=fingerprint, issue=False, confirm=False, rotate=False):
            master, slave = os.openpty()
            cmd = [*cli_command(), "worker", "enroll", "tls-worker", "--port", os.ttyname(slave)]
            if rotate:
                cmd.append("--rotate")

            def line():
                data = b""
                while b"\n" not in data and select.select([master], [], [], 6)[0]:
                    data += os.read(master, 4096)
                return data

            try:
                with subprocess.Popen(cmd, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
                    try:
                        self.assertTrue(line() == b"K32_CMD:STATUS\n")
                        os.write(master, (f"boot\r\nK32_STATUS node={name} role={role} api_tls=on "
                                          f"api_ca_pem_sha256={digest}\r\n").encode())
                        if issue:
                            data = line()
                            self.assertTrue(data.startswith(b"K32_CMD:TOKEN:k32w1.tls-worker."))
                            if confirm:
                                token = data[len(b"K32_CMD:TOKEN:"):].strip().decode()
                                os.write(master, b"K32_OK token stored, rebooting\n")
                                self.launch("--api-ca", str(self.anchor), credential=token)
                            else:
                                # Even a serial implementation which echoes the token on failure must be safe.
                                os.write(master, b"K32_ERR " + data)
                        out, err = child.communicate(timeout=35)
                        self.assertFalse(b"k32w1." in out + err)
                        self.assertEqual(child.returncode == 0, confirm, (out, err))
                        if confirm:
                            self.assertIn(b"Ready", out)
                        elif issue:
                            self.assertIn(b"--rotate", err)
                    finally:
                        if child.poll() is None:
                            child.kill()
            finally:
                os.close(master)
                os.close(slave)

        provision(name="neighbor")
        provision(role="control-plane")
        provision(digest="0" * 64)
        self.assertFalse(self.request(self.credentials)["items"])
        provision(issue=True)
        self.assertEqual(len(self.request(self.credentials)["items"]), 1)
        provision(issue=True, confirm=True, rotate=True)

    def test_move_between_authenticated_workers(self):
        self.move_between_workers(self.token, self.token)

    def test_move_between_scoped_workers(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        self.move_between_workers(self.enroll("tls-worker"), self.enroll("destination"))

    def test_worker_assignments_on_demand_device_and_module_pull(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        first, second = self.enroll("tls-worker"), self.enroll("destination")
        self.launch("--api-ca", str(self.anchor), credential=first)
        self.launch("--api-ca", str(self.anchor), name="destination", node_id=8, credential=second)
        self.until(lambda: self.request(self.lease) and self.request(self.lease.replace("tls-worker", "destination")))
        base = "/api/v1/namespaces/default"
        devices = "/apis/kube32.io/v1/namespaces/default/devices"
        self.request(devices, {"metadata": {"name": "sensor"}, "spec": {
            "nodeName": "destination", "driver": "chip-temp", "activation": "OnDemand", "idleSeconds": 30}}, "POST")
        self.request(base + "/secrets", {"metadata": {"name": "bridge"}, "data": {"LOC": "S0w="}}, "POST")
        self.request(base + "/configmaps", {"metadata": {"name": "map"}, "data": {"AREA": "West"}}, "POST")
        secret, config = base + "/secrets/bridge", base + "/configmaps/map"
        module = (Path(REPO) / "images/sd/svcprobe.wasm").read_bytes()
        digest = hashlib.sha256(module).hexdigest()
        image = "/apis/kube32.io/v1/images/" + digest
        for path in (secret, config, image):
            self.refused(403, path, credential=first)
        probe = {"name": "probe", "image": "wasm://inline/svcprobe", "resources": {"limits": {"memory": "16Ki"}},
                 "envFrom": [{"secretRef": {"name": "bridge"}}],
                 "env": [{"name": "HERE", "valueFrom": {"configMapKeyRef": {"name": "map", "key": "AREA"}}}],
                 "securityContext": {"capabilities": {"add": ["SERVICE_CALL"]}}}
        annotations = {"kube32.io/wasm-base64": base64.b64encode(module).decode()}
        pod = self.request(base + "/pods", {"metadata": {"name": "caller", "annotations": annotations}, "spec": {
            "nodeName": "tls-worker", "terminationGracePeriodSeconds": 0, "containers": [probe]}}, "POST")
        self.assertEqual(pod["metadata"]["annotations"]["kube32.io/wasm-sha256"], digest)
        caller = base + "/pods/caller"
        sensor = devices + "/sensor"
        self.until(lambda: self.request(caller).get("status", {}).get("phase") == "Running"
                   and self.request(sensor).get("status", {}).get("phase") == "Idle")
        self.assertEqual(self.request(secret, credential=first)["data"]["LOC"], "S0w=")
        self.assertEqual(self.request(config, credential=first)["data"]["AREA"], "West")
        for path in (secret, config, image, caller):
            self.refused(403, path, credential=second)
        self.refused(403, sensor + "/activate", {}, "POST", first)
        self.refused(403, sensor + "/activate?pod=default/caller", {}, "POST", second)
        self.refused(403, sensor + "/activate?pod=other/caller", {}, "POST", first)
        # Call from real Wasm on the first worker. The second must launch
        # the idle driver and serve its first simulated temperature sample.
        port = self.request(self.node)["status"]["daemonEndpoints"]["kubeletEndpoint"]["Port"]
        req = urllib.request.Request(f"http://127.0.0.1:{port}/call?u=http://sensor.default.svc/",
                                     headers={"X-Kube32-Pod": "default/caller"})
        with urllib.request.urlopen(req, timeout=12) as response:
            result = json.load(response)
        self.assertEqual(result["rc"], 200, result)
        # svcprobe returns only the first 64 bytes. Read the full sample
        # through the Pod server on the destination as well.
        self.assertIn('"node":"destination"', result["body"])
        remote = self.request("/api/v1/nodes/destination")["status"]["daemonEndpoints"]["kubeletEndpoint"]["Port"]
        direct = urllib.request.Request(f"http://127.0.0.1:{remote}/", headers={"X-Kube32-Pod": "default/sensor-driver"})
        with urllib.request.urlopen(direct, timeout=8) as response:
            sample = json.load(response)
        self.assertEqual(sample["node"], "destination")
        self.assertIn("temperature_c", sample["readings"])
        events = self.request(base + "/events")["items"]
        self.assertTrue(any(e["reason"] == "Started" and e["involvedObject"].get("uid") == pod["metadata"]["uid"]
                            and e.get("reportingInstance") == "tls-worker" for e in events))
        self.request(caller, method="DELETE")
        self.until(lambda: not self.request(caller))
        for path in (secret, config, image):
            self.refused(403, path, credential=first)
        self.refused(403, sensor + "/activate?pod=default/caller", {}, "POST", first)

    def test_scoped_worker_reboots_into_assigned_firmware(self):
        from test_kube32_cli import firmware_image
        self.context()
        credential = self.enroll("tls-worker")
        worker = self.launch("--api-ca", str(self.anchor), credential=credential)
        self.until(lambda: self.request(self.lease))
        fw = "/apis/kube32.io/v1/firmware"
        rollout = fw + "rollouts/firmware"
        path = self.home / "sample.bin"
        path.write_bytes(firmware_image("scoped-v2", size=30000))
        cmd = [*cli_command(), "firmware"]
        self.operator(*cmd, "push", path)
        self.refused(403, fw, credential=credential)
        self.refused(403, fw + "/image", credential=credential)
        self.refused(403, fw, method="DELETE", credential=credential)
        self.operator(*cmd, "rollout", "--selector", "kubernetes.io/hostname=tls-worker", "--no-wait")
        self.until(lambda: self.request(self.node)["metadata"]["annotations"].get("kube32.io/firmware"))
        self.refused(403, fw + "/image?sha256=" + "0" * 64, credential=credential)
        self.assertEqual(worker.wait(timeout=45), 0)
        self.launch("--api-ca", str(self.anchor), credential=credential)
        # Confirmation requires 30 continuous seconds of Ready heartbeats.
        deadline = time.monotonic() + 80
        while time.monotonic() < deadline:
            status = self.request(rollout).get("status", {})
            if status.get("phase") in ("Failed", "Complete"):
                break
            time.sleep(1)
        self.assertEqual(status.get("phase"), "Complete", status)
        self.assertEqual(status["updatedNodes"], 1)
        current = self.request(self.node)["metadata"]["annotations"]
        self.assertEqual(current["kube32.io/firmware-version"], "scoped-v2")
        self.assertEqual(current["kube32.io/firmware-state"], "Confirmed")
        self.assertEqual(current["kube32.io/firmware-sha256"], self.request(rollout)["spec"]["sha256"])
        self.until(lambda: any(ev.get("reason") == "FirmwareUpdated" and ev.get("reportingInstance") == "tls-worker"
                               for ev in self.request("/api/v1/namespaces/default/events")["items"]))
        self.assertFalse(credential in self.worker_log.read_text())

    def move_between_workers(self, first, second):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        self.launch("--api-ca", str(self.anchor), credential=first)
        self.launch("--api-ca", str(self.anchor), name="destination", node_id=8, credential=second)
        source = self.node
        target = "/api/v1/nodes/destination"
        pods = "/api/v1/namespaces/default/pods"

        def ready(path):
            return any(c["type"] == "Ready" and c["status"] == "True"
                       for c in self.request(path).get("status", {}).get("conditions", []))

        def count(node):
            port = self.request(node)["status"]["daemonEndpoints"]["kubeletEndpoint"]["Port"]
            req = urllib.request.Request(f"http://127.0.0.1:{port}/count", headers={"X-Kube32-Pod": "default/meter"})
            with urllib.request.urlopen(req, timeout=5) as response:
                return json.load(response)["requests"]

        self.until(lambda: ready(source) and ready(target))
        self.request(pods, {"metadata": {"name": "meter"}, "spec": {
            "nodeName": "tls-worker", "containers": [{"name": "echo", "image": "embedded/echo"}]}}, "POST")
        self.until(lambda: ready(pods + "/meter"))
        self.assertEqual(count(source), 1)
        if first != self.token:
            self.refused(403, pods + "/meter", credential=second)
            self.assertIn("stores", self.request(source + "/proxy/blobs"))
        checkpoints = "/apis/kube32.io/v1/namespaces/default/checkpoints"
        self.request(checkpoints, {"metadata": {"name": "move"}, "spec": {
            "action": "Move", "podName": "meter", "target": {"nodeName": "destination"}}}, "POST")
        self.until(lambda: self.request(checkpoints + "/move").get("status", {}).get("phase") in ("Failed", "Completed"))
        status = self.request(checkpoints + "/move")["status"]
        self.assertEqual(status["phase"], "Completed", status)
        self.assertEqual(self.request(pods + "/meter")["spec"]["nodeName"], "destination")
        self.assertEqual(count(target), 2)
        if first != self.token:
            self.refused(403, pods + "/meter", credential=first)
            self.assertEqual(self.request(pods + "/meter", credential=second)["spec"]["nodeName"], "destination")
            self.refused(403, checkpoints + "/move/data", credential=first)

    def test_worker_resolves_only_the_named_headless_endpoint(self):
        self.tls = ssl.create_default_context(cafile=str(self.anchor))
        self.launch("--api-ca", str(self.anchor))
        self.launch("--api-ca", str(self.anchor), name="destination", node_id=8)

        def ready(path):
            return any(c["type"] == "Ready" and c["status"] == "True"
                       for c in self.request(path).get("status", {}).get("conditions", []))

        self.until(lambda: ready(self.node) and ready("/api/v1/nodes/destination"))
        port = self.request(self.node)["status"]["daemonEndpoints"]["kubeletEndpoint"]["Port"]
        base = "/api/v1/namespaces/default"
        labels = {"app": "pair"}
        module = (Path(REPO) / "images/sd/svcprobe.wasm").read_bytes()
        annotations = {"kube32.io/wasm-base64": base64.b64encode(module).decode()}
        probe = {"name": "probe", "image": "wasm://inline/svcprobe", "resources": {"limits": {"memory": "16Ki"}}}
        for service, ip in (("peers", "None"), ("group", "")):
            self.request(base + "/services", {"metadata": {"name": service}, "spec": {
                "clusterIP": ip, "selector": labels, "ports": [{"port": 80, "targetPort": 8080}]}}, "POST")
        sets = "/apis/apps/v1/namespaces/default/statefulsets"
        self.request(sets, {"metadata": {"name": "pair"}, "spec": {
            "replicas": 2, "serviceName": "peers", "selector": {"matchLabels": labels},
            "template": {"metadata": {"labels": labels, "annotations": annotations}, "spec": {
                "nodeSelector": {"kubernetes.io/hostname": "destination"}, "containers": [probe]}}}}, "POST")
        self.request(base + "/pods", {"metadata": {"name": "caller", "annotations": annotations}, "spec": {
            "nodeName": "tls-worker", "containers": [
                dict(probe, securityContext={"capabilities": {"add": ["SERVICE_CALL"]}})]}}, "POST")
        self.until(lambda: ready(base + "/pods/caller") and ready(base + "/pods/pair-1"))

        def call(host):
            req = urllib.request.Request(f"http://127.0.0.1:{port}/call?u=http://{host}.default.svc/hello",
                                         headers={"X-Kube32-Pod": "default/caller"})
            with urllib.request.urlopen(req, timeout=8) as response:
                return json.load(response)

        for ordinal in (1, 0, 1):
            answer = call(f"pair-{ordinal}.peers")
            self.assertEqual(answer["rc"], 200, answer)
            self.assertEqual(answer["body"].strip(), f"hello from pair-{ordinal}")
        self.assertEqual(call("pair-1.group")["rc"], -2)
        self.assertEqual(call("pair-2.peers")["rc"], -2)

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
