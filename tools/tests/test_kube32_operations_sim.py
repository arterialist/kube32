"""Operator workflows using a real kubectl and a private, disposable simulator."""

import base64
import copy
import hashlib
import json
import os
import re
import shutil
import ssl
import subprocess
import tempfile
import time
import unittest
import urllib.error
import urllib.request

from kube32_under_test import REPO, cli_command, find_sim, free_port
from test_kube32_cli import firmware_image


@unittest.skipUnless(find_sim(), "requires kube32-sim")
class Simulator(unittest.TestCase):
    workers = ""
    extra_args = ()
    requires_kubectl = True

    def setUp(self):
        if self.requires_kubectl and not shutil.which("kubectl"):
            self.skipTest("requires kubectl")
        tmp = tempfile.TemporaryDirectory(prefix="kube32-operations-")
        self.addCleanup(tmp.cleanup)
        self.env = dict(os.environ, KUBECONFIG=os.path.join(tmp.name, "kubeconfig"), HOME=tmp.name)
        self.env.pop("KUBE32_API_TOKEN", None)
        self.env.pop("KUBE32_SD_ROOT", None)
        self.pod_port = free_port()
        self.log = open(os.path.join(tmp.name, "sim.log"), "w+b")
        self.addCleanup(self.log.close)
        self.command = [find_sim(), "--role", "standalone", "--workers", self.workers, "--port", "0",
                        "--ipc-port", str(free_port()), "--pod-port", str(self.pod_port), "--reconcile-interval", "200",
                        "--enable-flash", "--data-dir", os.path.join(tmp.name, "data"), *self.extra_args]
        self.addCleanup(self.stop)
        self.start()

    def start(self):
        # Read only the current boot, without moving the child's log offset.
        offset = self.log.seek(0, os.SEEK_END)
        self.sim = subprocess.Popen(self.command, env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 20
        self.port = None
        while time.monotonic() < deadline and self.sim.poll() is None:
            if self.port is None:
                with open(self.log.name, "rb") as reader:
                    reader.seek(offset)
                    ready = re.search(rb"\[READY\] Kube32 API Server listening on http://0\.0\.0\.0:(\d+)\r?\n", reader.read())
                if not ready:
                    time.sleep(0.05)
                    continue
                self.port = int(ready.group(1))
                self.assertGreater(self.port, 0)
                self.api = "http://127.0.0.1:%d" % self.port
            try:
                with urllib.request.urlopen(self.api + "/readyz", timeout=2) as res:
                    if res.status == 200:
                        return
            except OSError:
                pass
            time.sleep(0.1)
        self.log.seek(0)
        self.fail(self.log.read().decode(errors="replace")[-2000:])

    def stop(self):
        if not hasattr(self, "sim") or self.sim.poll() is not None:
            return
        self.sim.terminate()
        try:
            self.sim.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.sim.kill()
            self.sim.wait()
            self.fail("simulator did not stop after SIGTERM")
        self.assertEqual(self.sim.returncode, 0, "simulator crashed during shutdown")

    def kubectl(self, *args, body=None, success=True, timeout=35):
        result = subprocess.run(["kubectl", "--server", self.api, *args], env=self.env, text=True,
                                capture_output=True, input=json.dumps(body) if body else None, timeout=timeout)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result.stdout + result.stderr if not success else result.stdout


class RolloutHistory(Simulator):
    def test_undo_after_restart(self):
        with open(os.path.join(REPO, "images", "echo.wasm"), "rb") as f:
            module = f.read()
        target = "deployment/sampler"
        revision = "deployment.kubernetes.io/revision"
        cause = "kubernetes.io/change-cause"
        labels = {"app": "sampler"}
        initial = {"apiVersion": "apps/v1", "kind": "Deployment",
                   "metadata": {"name": "sampler", "annotations": {cause: "first working build"}},
                   "spec": {"replicas": 1, "revisionHistoryLimit": 2, "selector": {"matchLabels": labels},
                            "template": {"metadata": {"labels": labels, "annotations": {
                                "kube32.io/wasm-base64": base64.b64encode(module).decode()}},
                                "spec": {"terminationGracePeriodSeconds": 0,
                                         "containers": [{"name": "sensor", "image": "inline/sensor"}]}}}}

        def get(name):
            return json.loads(self.kubectl("get", name, "-o", "json"))

        def sets():
            return {int(rs["metadata"]["annotations"][revision]): rs for rs in get("rs")["items"]}

        def ready(number):
            self.kubectl("rollout", "status", target, "--timeout=30s")
            dep = get(target)
            self.assertEqual(dep["metadata"]["annotations"][revision], str(number))
            self.assertEqual(dep["status"]["availableReplicas"], 1)
            return dep

        self.kubectl("create", "-f", "-", body=initial)
        first = ready(1)
        rs1 = sets()[1]
        self.assertEqual(rs1["metadata"]["ownerReferences"][0]["uid"], first["metadata"]["uid"])
        pod = get("pods")["items"][0]
        self.assertEqual(pod["metadata"]["ownerReferences"][0]["uid"], rs1["metadata"]["uid"])
        self.assertIn(rs1["metadata"]["name"], self.kubectl("get", "rs", "-l", "app=sampler", "-o", "wide"))
        self.assertIn("first working build", self.kubectl("rollout", "history", target))
        self.assertIn("inline/sensor", self.kubectl("rollout", "history", target, "--revision=1"))

        # Remove every live reference to the inline module except for
        # its archived ReplicaSet, then interrupt the control plane.
        second = {"metadata": {"annotations": {cause: "factory build"}},
                  "spec": {"template": {"metadata": {"annotations": None},
                           "spec": {"containers": [{"name": "sensor", "image": "embedded/echo:v2"}]}}}}
        self.kubectl("patch", target, "--type=merge", "-p", json.dumps(second))
        ready(2)
        self.kubectl("wait", "--for=delete", "pod/" + pod["metadata"]["name"], "--timeout=20s")
        factory_pod, = get("pods")["items"]
        self.assertEqual(factory_pod["spec"]["containers"][0]["image"], "embedded/echo:v2")
        self.assertEqual(set(sets()), {1, 2})
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        ready(2)
        self.assertIn("factory build", self.kubectl("rollout", "history", target))
        self.kubectl("rollout", "undo", target, "--to-revision=1", "--dry-run=server")
        self.assertEqual(ready(2)["metadata"]["annotations"][cause], "factory build")
        self.kubectl("rollout", "undo", target)
        restored = ready(3)
        self.assertEqual(restored["metadata"]["annotations"][cause], "first working build")
        self.assertEqual(sets()[3]["metadata"]["uid"], rs1["metadata"]["uid"])
        self.assertEqual(set(sets()), {2, 3})
        self.kubectl("wait", "--for=delete", "pod/" + factory_pod["metadata"]["name"], "--timeout=20s")
        pod, = get("pods")["items"]
        self.assertEqual(pod["metadata"]["ownerReferences"][0]["uid"], rs1["metadata"]["uid"])
        self.assertEqual(pod["spec"]["containers"][0]["image"], "inline/sensor")
        self.assertEqual(pod["status"]["containerStatuses"][0]["imageID"],
                         "sha256:" + hashlib.sha256(module).hexdigest())
        self.kubectl("rollout", "pause", target)
        self.assertIn("paused", self.kubectl("rollout", "undo", target, success=False))
        self.kubectl("rollout", "resume", target)
        self.kubectl("rollout", "undo", target, "--to-revision=2")
        ready(4)
        self.kubectl("wait", "--for=delete", "pod/" + pod["metadata"]["name"], "--timeout=20s")
        self.kubectl("patch", target, "--type=merge", "-p", '{"spec":{"revisionHistoryLimit":0}}')
        ready(4)
        self.kubectl("wait", "--for=delete", "rs/" + rs1["metadata"]["name"], "--timeout=15s")
        self.assertEqual(set(sets()), {4})
        self.assertIn("no rollout history", self.kubectl("rollout", "undo", target, success=False))
        last = sets()[4]["metadata"]["name"]
        self.kubectl("delete", target, "--timeout=15s")
        self.kubectl("wait", "--for=delete", "rs/" + last, "--timeout=15s")
        self.assertEqual(sets(), {})


class PagedTables(Simulator):
    extra_args = ("--tls",)

    def test_plain_and_tls_tables(self):
        for i in range(5):
            self.kubectl("create", "-f", "-", body={
                "apiVersion": "v1", "kind": "ConfigMap",
                "metadata": {"name": f"room-{i}", "labels": {"wing": "east", "floor": str(i)}},
                "data": {"sample": "value"},
            })
        self.kubectl("create", "-f", "-", body={
            "apiVersion": "apps/v1", "kind": "Deployment",
            "metadata": {"name": "sample", "labels": {"wing": "east"}},
            "spec": {"replicas": 0, "selector": {"matchLabels": {"wing": "east", "app": "sample"}},
                     "template": {"metadata": {"labels": {"wing": "east", "app": "sample"}},
                                  "spec": {"containers": [{"name": "meter", "image": "wasm://embedded/echo"}]}}},
        })

        def check(*flags):
            listing = self.kubectl(*flags, "get", "configmaps", "-l", "wing=east", "-L", "floor",
                                   "--chunk-size=2", "--no-headers")
            rows = [line.split() for line in listing.splitlines()]
            self.assertEqual([(row[0], row[1], row[-1]) for row in rows],
                             [(f"room-{i}", "1", str(i)) for i in range(5)])
            deployed = self.kubectl(*flags, "get", "deployments", "-o", "wide", "--show-labels", "--no-headers")
            self.assertEqual(deployed.split()[:4], ["sample", "0/0", "0", "0"])
            self.assertEqual(deployed.split()[-4:], ["meter", "wasm://embedded/echo", "app=sample,wing=east", "wing=east"])

        check()
        home = self.env["HOME"]
        cert = os.path.join(home, "data", "kube32", "tls", "cert.der")
        if not os.path.isfile(cert):
            with open(self.log.name, "rb") as f:
                if b"[TLS] off: this build has no TLS" in f.read():
                    self.skipTest("simulator built without OpenSSL")
            self.fail("TLS simulator did not persist its certificate")
        ca = os.path.join(home, "ca.pem")
        with open(cert, "rb") as der, open(ca, "w", encoding="ascii") as pem:
            pem.write(ssl.DER_cert_to_PEM_cert(der.read()))
        self.stop()
        self.command.extend(["--token", "table-test"])
        self.start()
        self.api = f"https://127.0.0.1:{self.port}"
        check("--certificate-authority", ca, "--tls-server-name", "kube32-apiserver", "--token", "table-test")


class LargeFirmwareSlots(Simulator):
    workers = "board-b"
    extra_args = ("--firmware-slot-size", "5Mi")

    def test_slot_capacity(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "--timeout=20s")
        with urllib.request.urlopen(self.api + "/apis/kube32.io/v1/firmware", timeout=5) as response:
            self.assertEqual(json.load(response)["status"]["slotSize"], 5 * 1024 * 1024)
        nodes = json.loads(self.kubectl("get", "nodes", "-o", "json"))["items"]
        self.assertEqual(len(nodes), 2)
        for node in nodes:
            self.assertEqual(node["metadata"]["annotations"]["kube32.io/firmware-slot-bytes"], "5242880")


class MultiBoard(Simulator):
    workers = "board-b,board-c"

    def test_image_inventory(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "--timeout=20s")
        with open(os.path.join(REPO, "images", "echo.wasm"), "rb") as f:
            module = f.read()
        digest = "sha256:" + hashlib.sha256(module).hexdigest()
        ref = "embedded/echo@" + digest
        board = json.loads(self.kubectl("get", "node/board-b", "-o", "json"))
        inventory = board["status"]["images"]
        self.assertIn({"names": [ref], "sizeBytes": len(module)}, inventory)
        self.assertIn(ref, self.kubectl("get", "nodes", "-o",
                                       "jsonpath={.items[*].status.images[*].names[0]}").split())
        self.kubectl("run", "pinned", "--image=" + ref, "--restart=Never")
        self.kubectl("wait", "--for=condition=Ready", "pod/pinned", "--timeout=20s")
        self.assertEqual(self.kubectl("get", "pod/pinned", "-o", "jsonpath={.status.containerStatuses[0].imageID}"), digest)

        def announce(entries):
            self.kubectl("patch", "node/board-b", "--subresource=status", "--type=merge", "-p",
                         json.dumps({"status": {"images": entries}}))

        def pod(name, image):
            return {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": name},
                    "spec": {"nodeSelector": {"kubernetes.io/hostname": "board-b"},
                             "containers": [{"name": "app", "image": image}]}}

        # Emulate a worker registering a new firmware profile. A pending
        # request must be reconsidered on inventory change alone.
        announce([])
        pending = json.loads(self.kubectl("create", "-f", "-", "-o", "json", body=pod("exact", ref)))
        self.assertFalse(pending["spec"].get("nodeName"))
        self.assertIn("lack embedded image echo", str(pending["status"]))
        announce(inventory)
        self.kubectl("wait", "--for=condition=Ready", "pod/exact", "--timeout=20s")
        running = json.loads(self.kubectl("get", "pod/exact", "-o", "json"))
        self.assertEqual(running["metadata"]["uid"], pending["metadata"]["uid"])
        self.assertEqual(running["status"]["containerStatuses"][0]["imageID"], digest)
        self.assertEqual(running["spec"]["nodeName"], "board-b")

        # Direct binding bypasses placement. The worker independently
        # enforces the digest, even if a stale inventory advertised it.
        mismatch = pod("mismatch", "wasm://embedded/echo@sha256:" + "0" * 64)
        mismatch["spec"]["nodeName"] = "board-b"
        self.kubectl("create", "-f", "-", body=mismatch)
        self.kubectl("wait", "--for=jsonpath={.status.reason}=ErrImagePull", "pod/mismatch", "--timeout=20s")
        rejected = json.loads(self.kubectl("get", "pod/mismatch", "-o", "json"))
        self.assertEqual(rejected["status"]["containerStatuses"][0]["name"], "app")

        # A deliberately colliding inline name still runs the supplied
        # bytes instead of the driver compiled into the worker.
        inline = pod("supplied", "wasm://inline/driver-chip-temp")
        inline["metadata"]["annotations"] = {"kube32.io/wasm-base64": base64.b64encode(module).decode()}
        self.kubectl("create", "-f", "-", body=inline)
        self.kubectl("wait", "--for=condition=Ready", "pod/supplied", "--timeout=20s")
        self.assertEqual(self.kubectl("get", "pod/supplied", "-o", "jsonpath={.status.containerStatuses[0].imageID}"), digest)

    def test_local_volume(self):
        example = os.path.join(REPO, "examples", "local-volume")
        with open(os.path.join(example, "claim.json"), encoding="utf-8") as f:
            claim = json.load(f)
        with open(os.path.join(example, "writer.json"), encoding="utf-8") as f:
            writer = json.load(f)
        with open(os.path.join(REPO, "images", "sd", "sdnote.wasm"), "rb") as f:
            self.assertEqual(base64.b64decode(writer["metadata"]["annotations"]["kube32.io/wasm-base64"]), f.read())
        target = "pvc/notes"

        def create(obj):
            return json.loads(self.kubectl("create", "-f", "-", "-o", "json", body=obj))

        def get(name):
            return json.loads(self.kubectl("get", name, "-o", "json"))

        def consumer(name, board=None):
            pod = copy.deepcopy(writer)
            pod["metadata"]["name"] = name
            if board:
                pod["spec"]["nodeSelector"] = {"kubernetes.io/hostname": board}
            return create(pod)

        def readings(name):
            self.kubectl("wait", "--for=condition=Ready", "pod/" + name, "--timeout=25s")
            req = urllib.request.Request(f"http://127.0.0.1:{self.pod_port}/log",
                                         headers={"X-Kube32-Pod": "default/" + name})
            with urllib.request.urlopen(req, timeout=5) as response:
                return response.read().decode().splitlines()

        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        first = consumer("first", "board-b")
        self.assertFalse(first["spec"].get("nodeName"))
        original = create(claim)
        self.assertEqual(original["status"]["phase"], "Pending")
        self.kubectl("wait", "--for=jsonpath={.status.phase}=Bound", target, "--timeout=20s")
        bound = get(target)
        self.assertEqual(bound["metadata"]["annotations"]["volume.kubernetes.io/selected-node"], "board-b")
        self.assertEqual(bound["status"]["capacity"]["storage"], "64Ki")
        table = self.kubectl("get", "pvc", "-o", "wide")
        for column in ("notes", "Bound", "64Ki", "RWOP", "board-b"):
            self.assertIn(column, table)
        before = readings("first")
        self.assertEqual(len(before), 1)
        consumer("second")
        self.kubectl("wait", "--for=condition=PodScheduled=False", "pod/second", "--timeout=20s")
        self.assertIn("ReadWriteOncePod", str(get("pod/second")["status"]))
        self.kubectl("delete", "pod/first", "--timeout=20s")
        after = readings("second")
        self.assertEqual(after[:-1], before)
        self.assertEqual(get("pod/second")["spec"]["nodeName"], "board-b")

        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.assertEqual(get(target)["spec"]["volumeName"], bound["spec"]["volumeName"])
        restarted = readings("second")
        self.assertEqual(restarted[:-1], after)
        self.kubectl("delete", target, "--wait=false")
        self.assertIn("deletionTimestamp", get(target)["metadata"])
        self.kubectl("delete", "pod/second", "--timeout=20s")
        self.kubectl("wait", "--for=delete", target, "--timeout=20s")
        self.kubectl("create", "-f", example)
        self.assertNotEqual(get(target)["metadata"]["uid"], original["metadata"]["uid"])
        self.assertEqual(len(readings("writer")), 1)
        self.kubectl("delete", "pod/writer", "--timeout=20s")
        self.kubectl("create", "-f", os.path.join(example, "writer.json"))
        self.assertEqual(len(readings("writer")), 2)

    def test_temperature_daemonset(self):
        target = "daemonset/board-temperature"
        example = os.path.join(REPO, "examples", "board-temperature.json")
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("create", "-f", example)

        def pods():
            return json.loads(self.kubectl("get", "pods", "-l", "app=board-temperature", "-o", "json"))["items"]

        def sample(p):
            req = urllib.request.Request(f"http://127.0.0.1:{self.pod_port}/",
                                         headers={"X-Kube32-Pod": "default/" + p["metadata"]["name"]})
            with urllib.request.urlopen(req, timeout=4) as response:
                result = json.load(response)
            self.assertEqual(result["node"], p["spec"]["nodeName"])
            self.assertEqual(result["device"], "chip-temp-" + result["node"])
            self.assertTrue(result["ok"])
            self.assertIsInstance(result["readings"]["temperature_c"], (int, float))
            return result["uptime_ms"]

        def rollout():
            self.kubectl("rollout", "status", target, "--timeout=30s")
            current = json.loads(self.kubectl("get", target, "-o", "json"))
            self.assertEqual(current["status"]["observedGeneration"], current["metadata"]["generation"])
            for key in ("desiredNumberScheduled", "currentNumberScheduled", "numberReady",
                        "numberAvailable", "updatedNumberScheduled"):
                self.assertEqual(current["status"][key], 3, current)
            group = pods()
            self.assertEqual(len(group), 3)
            self.assertTrue(all(p["status"]["containerStatuses"][0]["ready"] for p in group))
            return {p["spec"]["nodeName"]: p["metadata"]["uid"] for p in group}

        original = rollout()
        nodes = json.loads(self.kubectl("get", "nodes", "-o", "json"))["items"]
        self.assertEqual(set(original), {n["metadata"]["name"] for n in nodes})
        readings = {p["metadata"]["uid"]: sample(p) for p in pods()}
        # With an explicit Pod target, /healthz belongs to the application.
        url = f"http://127.0.0.1:{self.pod_port}/healthz"
        with urllib.request.urlopen(url, timeout=4) as response:
            self.assertEqual(response.status, 200)
        req = urllib.request.Request(url, headers={"X-Kube32-Pod": "default/" + pods()[0]["metadata"]["name"]})
        with self.assertRaises(urllib.error.HTTPError) as missing:
            urllib.request.urlopen(req, timeout=4)
        self.assertEqual(missing.exception.code, 404)
        missing.exception.close()
        # A read that returns HTTP 404 must stall the surge on just one
        # board, while all three original sensors keep reporting.
        bad = '{"spec":{"template":{"spec":{"containers":[{"name":"sensor","readinessProbe":{"httpGet":{"path":"/missing"}}}]}}}}'
        self.kubectl("patch", target, "--type=strategic", "-p", bad)
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            group = pods()
            extra = [p for p in group if p["metadata"]["uid"] not in original.values()]
            if len(extra) == 1 and extra[0].get("status", {}).get("phase") == "Running":
                break
            time.sleep(0.2)
        else:
            self.fail(f"missing the surge Pod in {group}")
        timeout = self.kubectl("rollout", "status", target, "--timeout=2s", success=False)
        self.assertIn("timed out", timeout)
        group = pods()
        self.assertEqual(len(group), 4)
        self.assertEqual({p["spec"]["nodeName"]: p["metadata"]["uid"] for p in group
                          if p["status"]["containerStatuses"][0]["ready"] and "deletionTimestamp" not in p["metadata"]}, original)
        for p in group:
            if p["metadata"]["uid"] in readings:
                last = readings[p["metadata"]["uid"]]
                deadline = time.monotonic() + 5
                while sample(p) <= last:
                    if time.monotonic() >= deadline:
                        self.fail(f"no new sample on {p['spec']['nodeName']} during the stalled rollout")
                    time.sleep(0.2)
        # A newer revision supersedes the stalled one on that board.
        self.kubectl("replace", "-f", example)
        self.assertEqual(rollout(), original)
        self.kubectl("rollout", "restart", target)
        after = rollout()
        self.assertEqual(set(after), set(original))
        self.assertFalse(set(after.values()) & set(original.values()))
        self.kubectl("delete", target, "--timeout=10s")
        self.kubectl("wait", "--for=delete", "pod", "-l", "app=board-temperature", "--timeout=15s")
        self.assertFalse(pods())

    def test_cronjob(self):
        with open(os.path.join(REPO, "examples", "scheduled-job.json"), encoding="utf-8") as f:
            cron = json.load(f)
        # Run the same template on demand first. A manual run must not
        # advance the parent's schedule, even after a controller restart.
        cron["spec"]["suspend"] = True
        target = "cronjob/sensor-schedule"
        self.kubectl("create", "-f", "-", body=cron)
        table = self.kubectl("get", "cj", "-o", "wide")
        for field in ("sensor-schedule", "Asia/Kuala_Lumpur", "*/5 * * * *", "True", "wasm://inline/sensor-batch"):
            self.assertIn(field, table)
        self.kubectl("create", "job", "manual-sample", "--from=" + target)
        self.kubectl("wait", "--for=condition=Complete", "job/manual-sample", "--timeout=30s")
        self.assertIn("CHANNEL_0 mean=13 peak=16", self.kubectl("logs", "job/manual-sample"))
        self.stop()
        self.start()
        restored = json.loads(self.kubectl("get", target, "-o", "json"))
        self.assertNotIn("lastScheduleTime", restored["status"])
        self.kubectl("patch", target, "--type=merge", "-p", '{"spec":{"schedule":"* * * * *","suspend":false}}')
        deadline = time.monotonic() + 95
        while True:
            status = json.loads(self.kubectl("get", target, "-o", "json"))["status"]
            if status.get("lastScheduleTime"):
                break
            self.assertLess(time.monotonic(), deadline, status)
            time.sleep(0.6)
        self.kubectl("patch", target, "--type=merge", "-p", '{"spec":{"suspend":true}}')
        jobs = json.loads(self.kubectl("get", "jobs", "-o", "json"))["items"]
        scheduled, = [j for j in jobs if j["metadata"]["name"] != "manual-sample"]
        meta = scheduled["metadata"]
        self.assertEqual(meta["annotations"]["batch.kubernetes.io/cronjob-scheduled-timestamp"], status["lastScheduleTime"])
        self.assertEqual(meta["ownerReferences"][0]["uid"], restored["metadata"]["uid"])
        job = "job/" + meta["name"]
        self.kubectl("wait", "--for=condition=Complete", job, "--timeout=30s")
        self.assertIn("CHANNEL_0 mean=13 peak=16", self.kubectl("logs", job))
        self.kubectl("delete", target, "--timeout=10s")
        self.kubectl("wait", "--for=delete", job, "--timeout=10s")
        self.kubectl("wait", "--for=delete", "job/manual-sample", "--timeout=10s")

    def test_indexed_job(self):
        with open(os.path.join(REPO, "examples", "indexed-job.json")) as f:
            batch = json.load(f)
        batch["spec"]["suspend"] = True
        target = "job/sensor-batch"
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("create", "-f", "-", body=batch)
        self.kubectl("wait", "--for=condition=Suspended", target, "--timeout=10s")
        self.assertIn("Suspended", self.kubectl("get", target))
        self.assertFalse(json.loads(self.kubectl("get", "pods", "-o", "json"))["items"])
        self.kubectl("patch", target, "--type=merge", "-p", '{"spec":{"suspend":false}}')
        self.kubectl("wait", "--for=condition=Complete", target, "--timeout=30s")
        result = json.loads(self.kubectl("get", target, "-o", "json"))
        self.assertEqual(result["status"]["completedIndexes"], "0-3")
        self.assertEqual(result["status"]["succeeded"], 4)
        self.assertEqual(result["status"]["failed"], 0)
        table = self.kubectl("get", "jobs", "-o", "wide")
        for value in ("Complete", "4/4", "wasm://inline/sensor-batch"):
            self.assertIn(value, table)
        group = json.loads(self.kubectl("get", "pods", "-l", "batch.kubernetes.io/job-name=sensor-batch", "-o", "json"))["items"]
        self.assertEqual(len(group), 4)
        self.assertGreaterEqual(len({p["spec"]["nodeName"] for p in group}), 2)
        answers = ("13 peak=16", "4 peak=5", "42 peak=44", "75 peak=90")
        for p in group:
            i = int(p["metadata"]["labels"]["batch.kubernetes.io/job-completion-index"])
            self.assertEqual(p["status"]["phase"], "Succeeded")
            self.assertIn(f"CHANNEL_{i} mean={answers[i]}", self.kubectl("logs", p["metadata"]["name"]))
        self.assertIn("CHANNEL_", self.kubectl("logs", target))
        first = group[0]["metadata"]["name"]
        output = self.kubectl("logs", first)
        self.assertEqual(self.kubectl("logs", first, "--limit-bytes=7"), output[:7])
        self.assertEqual(self.kubectl("logs", first, "--since-time=2100-01-01T00:00:00Z"), "")
        self.assertEqual(self.kubectl("logs", first, "--tail=0", "--follow"), "")
        # Clear Pod history, restart from the same flash journal and
        # reconcile once more. A finished batch must stay finished.
        self.kubectl("delete", "pods", "-l", "app=sensor-batch", "--timeout=10s")
        self.stop()
        self.start()
        self.kubectl("wait", "--for=condition=Complete", target, "--timeout=10s")
        restored = json.loads(self.kubectl("get", target, "-o", "json"))
        self.assertEqual(restored["metadata"]["uid"], result["metadata"]["uid"])
        self.assertEqual(restored["status"], result["status"])
        self.assertFalse(json.loads(self.kubectl("get", "pods", "-l", "app=sensor-batch", "-o", "json"))["items"])
        self.kubectl("patch", target, "--type=merge", "-p", '{"spec":{"ttlSecondsAfterFinished":0}}')
        self.kubectl("wait", "--for=delete", target, "--timeout=10s")

    def test_canary_firmware(self):
        def firmware(*args):
            result = subprocess.run([*cli_command(), "firmware", *args, "--server", self.api],
                                    env=self.env, text=True, capture_output=True, timeout=35)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return result.stdout

        def versions():
            nodes = json.loads(self.kubectl("get", "nodes", "-o", "json"))["items"]
            return {n["metadata"]["name"]: n["metadata"]["annotations"]["kube32.io/firmware-sha256"] for n in nodes}

        def phase(value, timeout=30):
            self.kubectl("wait", "--for=jsonpath={.status.phase}=" + value, "fwr/firmware", "--timeout=%ds" % timeout)

        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("label", "node/board-b", "ring=canary")
        before = versions()
        with tempfile.NamedTemporaryFile(suffix=".bin") as image:
            image.write(firmware_image("canary-v2", size=30000))
            image.flush()
            firmware("push", image.name)
        firmware("rollout", "--selector", "ring=canary", "--paused")
        phase("Paused")
        self.assertIn("selected nodes: board-b", firmware("status"))
        self.kubectl("label", "node/board-c", "ring=canary")
        self.assertEqual(versions(), before)
        firmware("resume")
        # Confirmation includes 30 seconds of uninterrupted Ready heartbeats.
        deadline = time.monotonic() + 100
        while time.monotonic() < deadline:
            ro = json.loads(self.kubectl("get", "fwr/firmware", "-o", "json"))
            if ro["status"]["phase"] in ("Failed", "Complete"):
                break
            time.sleep(1)
        self.assertEqual(ro["status"]["phase"], "Complete", ro["status"])
        self.assertEqual(ro["status"]["updatedNodes"], 1)
        self.assertNotEqual(ro["spec"]["sha256"], before["board-b"])
        before["board-b"] = ro["spec"]["sha256"]
        self.assertEqual(versions(), before)
        # A second operation replaces a terminal rollout by UID/version.
        firmware("rollout", "-l", "kubernetes.io/hostname=board-c", "--paused")
        phase("Paused")
        self.assertIn("selected nodes: board-c", firmware("status"))
        firmware("abort")
        self.assertIn("rollout: none", firmware("status"))
        self.assertEqual(versions(), before)

    def test_pod_affinity(self):
        sample = os.path.join(REPO, "examples", "pod-affinity.yaml")
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("apply", "-f", sample)
        self.kubectl("wait", "--for=condition=Ready", "pod", "-l", "demo=pod-affinity", "--timeout=20s")
        pods = json.loads(self.kubectl("get", "pods", "-l", "demo=pod-affinity", "-o", "json"))["items"]
        where = {p["metadata"]["name"]: p["spec"]["nodeName"] for p in pods}
        self.assertEqual(where["primary"], where["companion"])
        self.assertNotEqual(where["primary"], where["standby"])
        self.kubectl("delete", "-f", sample)

    def test_board_quota(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("create", "namespace", "lab")

        def lab(*args, **kwargs):
            return self.kubectl("-n", "lab", *args, **kwargs)

        lab("apply", "-f", os.path.join(REPO, "examples", "board-quota.yaml"))
        lab("apply", "-f", os.path.join(REPO, "examples", "spread.yaml"))
        lab("wait", "--for=condition=ReplicaFailure", "deployment/distributed", "--timeout=20s")
        lab("wait", "--for=jsonpath={.status.used.pods}=2", "quota/board-budget", "--timeout=20s")
        dep = json.loads(lab("get", "deployment/distributed", "-o", "json"))
        failure = next(c for c in dep["status"]["conditions"] if c["type"] == "ReplicaFailure")
        self.assertEqual(failure["reason"], "FailedCreate")
        self.assertIn("exceeded quota: board-budget", failure["message"])
        self.assertIn("pods: 2/2", lab("get", "quota"))
        self.assertIn("requests.esp32.io/gpio", lab("describe", "quota/board-budget"))
        rejected = lab("create", "-f", "-", "--dry-run=server", success=False, body={
            "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "extra"},
            "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                      "resources": {"limits": {"memory": "16Ki"}}}]}})
        self.assertIn("exceeded quota: board-budget", rejected)
        self.assertEqual(len(json.loads(lab("get", "pods", "-o", "json"))["items"]), 2)
        lab("patch", "quota/board-budget", "--type=merge", "-p", '{"spec":{"hard":{"pods":"3"}}}')
        lab("rollout", "status", "deployment/distributed", "--timeout=30s")
        lab("wait", "--for=jsonpath={.status.used.pods}=3", "quota/board-budget", "--timeout=20s")
        pods = json.loads(lab("get", "pods", "-o", "json"))["items"]
        self.assertEqual(len({p["spec"]["nodeName"] for p in pods}), 3)
        self.assertIn("pods: 3/3", lab("get", "quota/board-budget"))
        lab("scale", "deployment/distributed", "--replicas=0")
        lab("wait", "--for=jsonpath={.status.used.pods}=0", "quota/board-budget", "--timeout=25s")
        lab("delete", "quota/board-budget")
        lab("create", "quota", "samples", "--hard=configmaps=1")
        lab("create", "configmap", "a")
        self.assertIn("exceeded quota: samples", lab("create", "configmap", "b", success=False))
        self.kubectl("create", "configmap", "b")

    def test_limit_range(self):
        self.kubectl("create", "namespace", "lab")

        def lab(*args, **kwargs):
            return self.kubectl("-n", "lab", *args, **kwargs)

        lab("apply", "-f", os.path.join(REPO, "examples", "board-limits.yaml"))
        lab("apply", "-f", os.path.join(REPO, "examples", "board-quota.yaml"))
        lab("create", "quota", "compute", "--hard=requests.cpu=250m,limits.cpu=1")
        self.assertIn("board-limits", lab("get", "limits"))
        self.assertIn("PersistentVolumeClaim", lab("describe", "limits/board-limits"))
        # kubectl run validates image names before it contacts the API.
        image = "--image=embedded/echo:v1"
        preview = json.loads(lab("run", "preview", image, "--dry-run=server", "-o", "json"))
        expected = {"requests": {"memory": "32Ki", "cpu": "125m"}, "limits": {"memory": "64Ki", "cpu": "500m"}}
        self.assertEqual(preview["spec"]["containers"][0]["resources"], expected)
        over = {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": "over"},
                "spec": {"containers": [{"name": "echo", "image": "embedded/echo:v1",
                                         "resources": {"requests": {"cpu": "251m"}}}]}}
        self.assertIn("requests.cpu=251m", lab("create", "-f", "-", body=over, success=False))
        self.assertEqual(json.loads(lab("get", "pods", "-o", "json"))["items"], [])
        lab("create", "deployment", "sampling", image, "--replicas=2")
        lab("rollout", "status", "deployment/sampling", "--timeout=25s")
        running = json.loads(lab("get", "pods", "-o", "json"))["items"]
        self.assertEqual(len(running), 2)
        for pod in running:
            self.assertEqual(pod["spec"]["containers"][0]["resources"], expected)
        lab("wait", "--for=jsonpath={.status.used.pods}=2", "quota/board-budget", "--timeout=20s")
        lab("wait", r"--for=jsonpath={.status.used.requests\.cpu}=250m", "quota/compute", "--timeout=20s")
        compute = json.loads(lab("get", "quota/compute", "-o", "json"))
        self.assertEqual(compute["status"]["used"], {"requests.cpu": "250m", "limits.cpu": "1"})
        self.assertIn("LimitRange board-limits", lab("create", "-f", "-", success=False, body={
            "apiVersion": "v1", "kind": "PersistentVolumeClaim", "metadata": {"name": "large"},
            "spec": {"accessModes": ["ReadWriteOnce"], "resources": {"requests": {"storage": "65Ki"}}}}))
        lab("delete", "limits/board-limits")
        self.assertIn("must specify", lab("run", "missing", image, "--dry-run=server", success=False))
        self.assertEqual(len(json.loads(lab("get", "pods", "-o", "json"))["items"]), 2)

    def test_finalizers(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "--timeout=20s")
        hold = "sampling.example.org/archive"
        pod = "pod/recorder"
        initial = json.loads(self.kubectl("create", "-f", "-", "-o", "json", body={
            "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "recorder", "finalizers": [hold]},
            "spec": {"nodeSelector": {"kubernetes.io/hostname": "board-b"}, "terminationGracePeriodSeconds": 1,
                     "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1"}]}}))
        self.kubectl("wait", "--for=condition=Ready", pod, "--timeout=20s")
        self.kubectl("delete", pod, "--wait=false")
        self.kubectl("wait", "--for=jsonpath={.status.reason}=Terminated", pod, "--timeout=20s")
        stopped = json.loads(self.kubectl("get", pod, "-o", "json"))
        self.assertEqual(stopped["metadata"]["uid"], initial["metadata"]["uid"])
        self.assertEqual(stopped["metadata"]["finalizers"], [hold])
        self.assertEqual(stopped["status"]["phase"], "Failed")
        patch = json.dumps([{"op": "test", "path": "/metadata/uid", "value": initial["metadata"]["uid"]},
                            {"op": "test", "path": "/metadata/finalizers/0", "value": hold},
                            {"op": "remove", "path": "/metadata/finalizers/0"}])
        self.kubectl("patch", pod, "--type=json", "-p", patch, "--dry-run=server")
        self.kubectl("patch", pod, "--type=json", "-p", patch)
        self.kubectl("wait", "--for=delete", pod, "--timeout=10s")

    def test_namespace_deletion(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "--timeout=20s")
        lab = json.loads(self.kubectl("create", "namespace", "lab", "-o", "json"))
        self.kubectl("create", "configmap", "archive", "--from-literal=keep=yes")
        self.kubectl("create", "-n", "lab", "-f", "-", body={
            "apiVersion": "v1", "kind": "ConfigMap",
            "metadata": {"name": "archive", "finalizers": ["lab.example.com/archive"]}})
        labels = {"app": "sample"}
        self.kubectl("create", "-n", "lab", "-f", "-", body={
            "apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "sample"},
            "spec": {"replicas": 1, "selector": {"matchLabels": labels},
                     "template": {"metadata": {"labels": labels}, "spec": {
                         "nodeSelector": {"kubernetes.io/hostname": "board-b"},
                         "terminationGracePeriodSeconds": 2,
                         "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                         "resources": {"limits": {"memory": "16Ki"}}}]}}}})
        self.kubectl("rollout", "status", "-n", "lab", "deployment/sample", "--timeout=20s")
        pods = json.loads(self.kubectl("get", "pods", "-n", "lab", "-o", "json"))["items"]
        self.assertEqual([p["spec"]["nodeName"] for p in pods], ["board-b"])
        self.kubectl("delete", "namespace/lab", "--wait=false")
        blocked = self.kubectl("create", "configmap", "late", "-n", "lab", success=False)
        self.assertIn("unable to create new content in namespace lab", blocked)
        self.kubectl("wait", "--for=delete", "pod/" + pods[0]["metadata"]["name"], "-n", "lab", "--timeout=25s")
        self.kubectl("wait", "--for=jsonpath={.metadata.deletionGracePeriodSeconds}=0",
                     "configmap/archive", "-n", "lab", "--timeout=20s")
        self.sim.kill()
        self.sim.wait(timeout=5)
        self.start()
        pending = json.loads(self.kubectl("get", "namespace/lab", "-o", "json"))
        self.assertEqual(pending["status"]["phase"], "Terminating")
        self.assertEqual(lab["metadata"]["uid"], pending["metadata"]["uid"])
        self.kubectl("patch", "configmap/archive", "-n", "lab", "--type=merge", "-p",
                     json.dumps({"metadata": {"finalizers": []}}))
        self.kubectl("wait", "--for=delete", "namespace/lab", "--timeout=25s")
        replacement = json.loads(self.kubectl("create", "namespace", "lab", "-o", "json"))
        self.assertNotEqual(lab["metadata"]["uid"], replacement["metadata"]["uid"])
        for kind in ("pods", "deployments", "configmaps"):
            self.assertEqual(json.loads(self.kubectl("get", kind, "-n", "lab", "-o", "json"))["items"], [])
        self.assertEqual(self.kubectl("get", "configmap/archive", "-o", "jsonpath={.data.keep}"), "yes")

    def test_namespace_affinity(self):
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "--timeout=20s")
        label = "kubernetes.io/metadata.name"
        lab = json.loads(self.kubectl("create", "namespace", "lab", "-o", "json"))
        self.assertEqual(lab["metadata"]["labels"][label], "lab")
        lab = json.loads(self.kubectl("patch", "namespace/lab", "--type=merge", "-p",
                                      json.dumps({"metadata": {"labels": {label: "default"}}}), "-o", "json"))
        self.assertEqual(lab["metadata"]["labels"][label], "lab")
        containers = [{"name": "echo", "image": "wasm://embedded/echo:v1", "resources": {"limits": {"memory": "16Ki"}}}]
        host = "kubernetes.io/hostname"
        self.kubectl("create", "-n", "lab", "-f", "-", body={
            "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "source", "labels": {"app": "sensor"}},
            "spec": {"nodeSelector": {host: "board-b"}, "containers": containers}})
        self.kubectl("wait", "-n", "lab", "--for=condition=Ready", "pod/source", "--timeout=20s")
        term = {"labelSelector": {"matchLabels": {"app": "sensor"}},
                "namespaceSelector": {"matchLabels": {"team": "instruments"}}}
        spec = {"containers": containers, "affinity": {"podAffinity": {
            "requiredDuringSchedulingIgnoredDuringExecution": [term]}}}
        pod = {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": "collector"}, "spec": spec}
        error = self.kubectl("create", "-f", "-", "--validate=false", body=pod, success=False)
        self.assertIn("topologyKey", error)
        term["topologyKey"] = host
        waiting = json.loads(self.kubectl("create", "-f", "-", "-o", "json", body=pod))
        self.assertFalse(waiting["spec"].get("nodeName"))
        self.assertIn("pod affinity", str(waiting["status"]["conditions"]))
        self.kubectl("label", "namespace/lab", "team=instruments")
        self.kubectl("wait", "--for=condition=Ready", "pod/collector", "--timeout=20s")
        self.kubectl("label", "namespace/lab", "team-")
        running = json.loads(self.kubectl("get", "pod/collector", "-o", "json"))
        self.assertEqual(waiting["metadata"]["uid"], running["metadata"]["uid"])
        self.assertEqual(running["spec"]["nodeName"], "board-b")
        self.assertEqual(running["status"]["phase"], "Running")

    def test_replica_spread(self):
        sample = os.path.join(REPO, "examples", "spread.yaml")
        budget = os.path.join(REPO, "examples", "disruption-budget.yaml")
        self.kubectl("wait", "--for=condition=Ready", "node/board-b", "node/board-c", "--timeout=20s")
        self.kubectl("apply", "-f", sample)
        self.kubectl("apply", "-f", budget)
        watch = ("rollout", "status", "deployment/distributed", "--timeout=25s")

        def allowed(count):
            self.kubectl("wait", "--for=jsonpath={.status.disruptionsAllowed}=" + str(count),
                         "pdb/distributed", "--timeout=20s")

        def replicas():
            return json.loads(self.kubectl("get", "pods", "-l", "app=distributed", "-o", "json"))["items"]

        def running(pods):
            return {p["spec"]["nodeName"]: p["metadata"]["uid"] for p in pods
                    if p["status"]["phase"] == "Running" and "deletionTimestamp" not in p["metadata"]}

        self.kubectl(*watch)
        allowed(1)
        before = running(replicas())
        self.assertEqual(len(before), 3)
        evicted = before.pop("board-b")
        self.kubectl("taint", "node", "board-b", "example.com/service=repair:NoExecute")
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            pods = replicas()
            pending = [p for p in pods if not p["spec"].get("nodeName")]
            if len(pods) == 3 and len(pending) == 1 and running(pods) == before:
                break
            time.sleep(0.2)
        else:
            self.fail(f"expected two surviving replicas and a pending replacement, got {pods}")
        replacement = pending[0]
        allowed(0)
        self.assertNotEqual(replacement["metadata"]["uid"], evicted)
        self.assertIn("topology spread", str(replacement["status"]["conditions"]))
        self.kubectl("taint", "node", "board-b", "example.com/service:NoExecute-")
        self.kubectl(*watch)
        allowed(1)
        self.assertEqual(running(replicas()), {**before, "board-b": replacement["metadata"]["uid"]})
        self.kubectl("delete", "-f", budget)
        self.kubectl("delete", "-f", sample)


class HealthProbes(Simulator):
    def start(self):
        self.ingress = free_port()
        self.command.extend(["--ingress-port", str(self.ingress)])
        super().start()

    def test_application_health(self):
        with open(os.path.join(REPO, "images", "sd", "svcprobe.wasm"), "rb") as f:
            module = base64.b64encode(f.read()).decode("ascii")
        labels = {"app": "sample"}
        container = {
            "name": "sample", "image": "wasm://inline/svcprobe",
            "ports": [{"name": "http", "containerPort": 8080}],
            "resources": {"requests": {"memory": "32Ki"}},
            "startupProbe": {"httpGet": {"path": "/hello", "port": "http"}, "initialDelaySeconds": 2, "periodSeconds": 1},
            "readinessProbe": {"httpGet": {"path": "/readyz", "port": 8080}, "periodSeconds": 1,
                               "successThreshold": 2, "failureThreshold": 2},
            "livenessProbe": {"httpGet": {"path": "/healthz", "port": "http"}, "periodSeconds": 1, "failureThreshold": 2},
        }

        def create(version, kind, spec, meta=None):
            return json.loads(self.kubectl("create", "-f", "-", "-o", "json", body={
                "apiVersion": version, "kind": kind, "metadata": {"name": "sample", **(meta or {})}, "spec": spec,
            }))

        def control(path):
            req = urllib.request.Request("http://127.0.0.1:%d/%s" % (self.pod_port, path),
                                         headers={"X-Kube32-Pod": "default/sample"}, method="POST", data=b"")
            with urllib.request.urlopen(req, timeout=3) as res:
                self.assertEqual(res.status, 204)

        def expect_route(expected):
            deadline = time.monotonic() + 6
            while True:
                try:
                    with urllib.request.urlopen("http://127.0.0.1:%d/hello" % self.ingress, timeout=3) as resp:
                        code = resp.status
                        self.assertIn(b"hello from sample", resp.read())
                except urllib.error.HTTPError as exc:
                    code = exc.code
                    exc.close()
                if code == expected or time.monotonic() >= deadline:
                    self.assertEqual(code, expected)
                    return
                time.sleep(0.1)

        def check(ready, restarts):
            self.kubectl("wait", "--for=condition=Ready=" + str(ready), "pod/sample", "--timeout=25s")
            pod = json.loads(self.kubectl("get", "pod/sample", "-o", "json"))
            self.assertEqual(pod["metadata"]["uid"], uid)
            st = pod["status"]["containerStatuses"][0]
            self.assertEqual(st["ready"], ready)
            self.assertEqual(st["restartCount"], restarts)
            slices = json.loads(self.kubectl("get", "endpointslices", "-o", "json"))["items"]
            eps = [ep for s in slices if s["metadata"]["labels"]["kubernetes.io/service-name"] == "sample"
                   for ep in s["endpoints"]]
            self.assertEqual([ep["conditions"]["ready"] for ep in eps], [ready])
            expect_route(200 if ready else 503)
            return st

        create("v1", "Service", {"selector": labels, "ports": [{"port": 80, "targetPort": "http"}]})
        route = {"path": "/hello", "pathType": "Prefix", "backend": {"service": {"name": "sample", "port": {"number": 80}}}}
        create("networking.k8s.io/v1", "Ingress", {"rules": [{"http": {"paths": [route]}}]})
        create("policy/v1", "PodDisruptionBudget", {"minAvailable": 1, "selector": {"matchLabels": labels}})
        created = create("v1", "Pod", {"containers": [container]},
                         {"labels": labels, "annotations": {"kube32.io/wasm-base64": module}})
        uid = created["metadata"]["uid"]
        self.kubectl("wait", "--for=jsonpath={.status.phase}=Running", "pod/sample", "--timeout=20s")
        self.assertFalse(check(False, 0)["started"])
        self.assertTrue(check(True, 0)["started"])
        self.kubectl("wait", "--for=jsonpath={.status.currentHealthy}=1", "pdb/sample", "--timeout=10s")
        control("drain")
        self.assertTrue(check(False, 0)["started"])
        self.kubectl("wait", "--for=jsonpath={.status.currentHealthy}=0", "pdb/sample", "--timeout=10s")
        control("resume")
        self.assertTrue(check(True, 0)["started"])
        control("fault")
        backoff = check(False, 0)
        self.assertEqual(backoff["state"]["waiting"]["reason"], "CrashLoopBackOff")
        self.assertEqual(backoff["lastState"]["terminated"]["reason"], "LivenessProbeFailed")
        self.assertIn("503", backoff["lastState"]["terminated"]["message"])
        self.assertEqual(check(True, 1)["lastState"]["terminated"]["exitCode"], 137)
        events = self.kubectl("get", "events", "-o", "json")
        self.assertIn("Readiness probe failed", events)
        self.assertIn("Liveness probe failed", events)


class Operations(Simulator):
    def test_top_full_roster(self):
        count = 16  # well beyond the old 1536-byte push
        self.kubectl("create", "deployment", "readers", "--image=embedded/echo:v1", f"--replicas={count}")
        self.kubectl("rollout", "status", "deployment/readers", "--timeout=40s")
        pods = json.loads(self.kubectl("get", "pods", "-l", "app=readers", "-o", "json"))["items"]
        expected = {p["metadata"]["name"]: p["metadata"]["uid"] for p in pods}
        self.assertEqual(len(expected), count)
        path = "/apis/metrics.k8s.io/v1beta1/namespaces/default/pods"
        deadline = time.monotonic() + 30
        while True:
            items = json.loads(self.kubectl("get", "--raw", path))["items"]
            actual = {p["metadata"]["name"]: p["metadata"].get("uid") for p in items}
            if actual == expected and all("cpu" in p["containers"][0]["usage"] for p in items):
                break
            if time.monotonic() >= deadline:
                self.fail(f"Missing or stale samples for {expected.keys() - actual.keys()}: {items[:2]}")
            time.sleep(0.5)
        rows = self.kubectl("top", "pods", "-l", "app=readers", "--no-headers").splitlines()
        self.assertEqual({r.split()[0] for r in rows}, set(expected))
        self.assertTrue(all("<unknown>" not in r for r in rows))
        self.assertIn("esp32-node-01", self.kubectl("top", "nodes"))

    def test_pin_reservation_survives_restart(self):
        self.kubectl("wait", "--for=condition=Ready", "node/esp32-node-01", "--timeout=20s")

        def claim(name, key):
            pod = {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": name},
                   "spec": {"terminationGracePeriodSeconds": 1, "containers": [
                       {"name": "echo", "image": "wasm://embedded/echo:v1",
                        "resources": {"requests": {"memory": "16Ki", key: 1}}}]}}
            return json.loads(self.kubectl("create", "-f", "-", "-o", "json", body=pod))

        owner = claim("analog", "esp32.io/adc1-channel-1")
        self.kubectl("wait", "--for=condition=Ready", "pod/analog", "--timeout=20s")
        waiting = claim("digital", "esp.io/gpio-2")
        self.assertFalse(waiting["spec"].get("nodeName"))
        self.assertIn("Insufficient esp32.io/gpio-2", str(waiting["status"]["conditions"]))

        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.kubectl("wait", "--for=condition=Ready", "pod/analog", "--timeout=20s")
        pods = json.loads(self.kubectl("get", "pods", "-o", "json"))["items"]
        by_name = {p["metadata"]["name"]: p for p in pods}
        self.assertEqual(by_name["analog"]["metadata"]["uid"], owner["metadata"]["uid"])
        self.assertFalse(by_name["digital"]["spec"].get("nodeName"))
        self.kubectl("delete", "pod/analog", "--timeout=20s")
        self.kubectl("wait", "--for=condition=Ready", "pod/digital", "--timeout=25s")
        after = json.loads(self.kubectl("get", "pod/digital", "-o", "json"))
        self.assertEqual(after["metadata"]["uid"], waiting["metadata"]["uid"])

    def test_probes_metrics_and_durable_acknowledgement(self):
        def inspect():
            self.assertEqual(self.kubectl("get", "--raw", "/livez"), "ok")
            checks = self.kubectl("get", "--raw", "/readyz?verbose")
            for name in ("storage", "scheduler", "deployments", "kubelet", "watches", "startup"):
                self.assertIn("[+]%s ok" % name, checks)
            self.assertNotIn("[-]", checks)
            with urllib.request.urlopen(self.api + "/metrics", timeout=2) as res:
                self.assertIn("version=0.0.4", res.headers["Content-Type"])
                text = res.read().decode("ascii")
            self.assertTrue(text.endswith("\n"))
            samples = [line.split() for line in text.splitlines() if not line.startswith("#")]
            values = {key: float(value) for key, value in samples}
            self.assertEqual(len(values), len(samples))
            self.assertEqual(values["kube32_ready"], 1)
            self.assertEqual(values['kube32_ready_check{check="storage"}'], 1)
            self.assertGreater(values["kube32_api_request_duration_seconds_count"], 0)
            for key in ("queue_bytes", "queue_operations", "dropped_bytes_total", "storage_errors_total"):
                self.assertEqual(values["kube32_log_" + key], 0)
            self.assertNotIn("private-value", text)
            return values

        self.kubectl("create", "configmap", "restart", "--from-literal=key=private-value")
        read = ("get", "configmap", "restart", "-o", "json")
        before = json.loads(self.kubectl(*read))
        # No graceful stop, housekeeping interval or shutdown flush to
        # rescue an API request acknowledged before it became durable.
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        after = json.loads(self.kubectl(*read))
        for key in ("uid", "resourceVersion"):
            self.assertEqual(before["metadata"][key], after["metadata"][key])
        self.assertEqual(after["data"], {"key": "private-value"})
        metrics = inspect()
        self.assertEqual(metrics["kube32_journal_enabled"], 1)
        self.assertGreaterEqual(metrics["kube32_store_revision"], int(after["metadata"]["resourceVersion"]))
        self.assertGreater(metrics["kube32_journal_live_keys"], 0)
        self.assertEqual(metrics["kube32_journal_write_errors_total"], 0)

        self.stop()
        self.command.remove("--enable-flash")
        self.start()
        metrics = inspect()
        self.assertEqual(metrics["kube32_journal_enabled"], 0)
        self.assertNotIn("kube32_journal_capacity_bytes", metrics)

    def test_board_placement(self):
        self.kubectl("wait", "--for=condition=Ready", "nodes", "--all", "--timeout=20s")
        node = json.loads(self.kubectl("get", "nodes", "-o", "json"))["items"][0]["metadata"]["name"]
        self.kubectl("label", "node", node, "example.com/line=west")
        self.kubectl("taint", "node", node, "example.com/reserved=room:NoSchedule")
        term = {"matchExpressions": [{"key": "example.com/line", "operator": "In", "values": ["west"]}]}
        pod = {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": "waiting"},
               "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo:v1"}],
                        "terminationGracePeriodSeconds": 1,
                        "affinity": {"nodeAffinity": {"requiredDuringSchedulingIgnoredDuringExecution": {
                            "nodeSelectorTerms": [term]}}}}}
        created = json.loads(self.kubectl("create", "-f", "-", "-o", "json", body=pod))
        self.assertFalse(created["spec"].get("nodeName"))
        self.assertIn("untolerated taint", str(created["status"]["conditions"]))
        pod["metadata"]["name"] = "allowed"
        pod["spec"]["tolerations"] = [{"key": "example.com/reserved", "operator": "Equal",
                                       "value": "room", "effect": "NoSchedule"}]
        self.kubectl("create", "-f", "-", body=pod)
        self.kubectl("wait", "--for=condition=Ready", "pod/allowed", "--timeout=20s")
        self.kubectl("cordon", node)
        self.kubectl("taint", "nodes", node, "example.com/reserved:NoSchedule-")
        self.assertFalse(json.loads(self.kubectl("get", "pod/waiting", "-o", "json"))["spec"].get("nodeName"))
        self.kubectl("uncordon", node)
        self.kubectl("wait", "--for=condition=Ready", "pod/waiting", "--timeout=20s")
        self.kubectl("label", "node", node, "example.com/line=east", "--overwrite")
        self.kubectl("taint", "node", node, "example.com/reserved=room:NoSchedule")
        waiting = json.loads(self.kubectl("get", "pod/waiting", "-o", "json"))
        self.assertEqual(waiting["metadata"]["uid"], created["metadata"]["uid"])
        self.assertEqual(waiting["spec"]["nodeName"], node)
        self.assertEqual(waiting["status"]["phase"], "Running")
        self.assertNotIn("deletionTimestamp", waiting["metadata"])

    def test_stalled_revision_and_recovery(self):
        image = "wasm://embedded/echo:v1"
        app = "deployment/rolling"
        labels = {"app": "rolling"}
        template = {"metadata": {"labels": labels}, "spec": {"terminationGracePeriodSeconds": 1, "containers": [
            {"name": "web", "image": image, "resources": {"requests": {"memory": "32Ki"}, "limits": {"memory": "32Ki"}}}]}}
        manifest = {"kind": "Deployment", "apiVersion": "apps/v1", "metadata": {"name": "rolling"},
                    "spec": {"replicas": 3, "selector": {"matchLabels": labels}, "template": template,
                             "strategy": {"rollingUpdate": {"maxSurge": 1, "maxUnavailable": 0}},
                             "progressDeadlineSeconds": 6}}
        self.kubectl("apply", "-f", "-", body=manifest)
        watch = ("rollout", "status", app, "--timeout=25s")
        self.kubectl(*watch)
        self.kubectl("set", "image", app, "web=wasm://embedded/not-an-image:v2")
        self.assertIn("exceeded its progress deadline", self.kubectl(*watch, success=False))
        status = json.loads(self.kubectl("get", app, "-o", "json"))["status"]
        self.assertEqual(status["availableReplicas"], 3)
        pods = json.loads(self.kubectl("get", "pods", "-l", "app=rolling", "-o", "json"))["items"]
        self.assertLessEqual(len(pods), 4)
        healthy = [p for p in pods if p["status"]["phase"] == "Running" and "deletionTimestamp" not in p["metadata"]]
        self.assertEqual([p["spec"]["containers"][0]["image"] for p in healthy], [image] * 3)
        self.kubectl("set", "image", app, "web=wasm://embedded/echo:v3")
        self.kubectl(*watch)
        status = json.loads(self.kubectl("get", app, "-o", "json"))["status"]
        for key in ("updatedReplicas", "availableReplicas", "replicas"):
            self.assertEqual(status[key], 3, status)
