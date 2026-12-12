"""DaemonSet history and undo with stock kubectl and a flash-backed control plane."""

import base64
import hashlib
import json
from pathlib import Path

from kube32_under_test import REPO
from test_kube32_operations_sim import Simulator


class DaemonSetHistory(Simulator):
    target = "daemonset/probe"
    cause = "kubernetes.io/change-cause"
    label = "controller-revision-hash"

    def get(self, kind):
        return json.loads(self.kubectl("get", kind, "-o", "json"))

    def history(self):
        return {i["revision"]: i for i in self.get("controllerrevisions.apps")["items"]}

    def active(self, image):
        self.kubectl("rollout", "status", self.target, "--timeout=30s")
        agent = self.get(self.target)
        self.assertEqual(agent["metadata"]["generation"], agent["status"]["observedGeneration"])
        self.assertEqual(agent["status"]["numberAvailable"], 1)
        pod, = [p for p in self.get("pods")["items"] if not p["metadata"].get("deletionTimestamp")]
        self.assertEqual(pod["spec"]["containers"][0]["image"], image)
        self.assertEqual(pod["metadata"]["ownerReferences"][0]["uid"], agent["metadata"]["uid"])
        return pod

    def test_restore_driver_after_power_loss(self):
        module = (Path(REPO) / "images/echo.wasm").read_bytes()
        labels = {"app": "probe"}
        initial = {
            "apiVersion": "apps/v1", "kind": "DaemonSet",
            "metadata": {"name": "probe", "annotations": {self.cause: "calibrated sensor"}},
            "spec": {"revisionHistoryLimit": 1, "selector": {"matchLabels": labels},
                     "template": {"metadata": {"labels": labels, "annotations": {
                         "kube32.io/wasm-base64": base64.b64encode(module).decode()}},
                         "spec": {"terminationGracePeriodSeconds": 0,
                                  "containers": [{"name": "sensor", "image": "inline/probe"}]}}}}
        self.kubectl("create", "-f", "-", body=initial)
        first = self.active("inline/probe")
        record = self.history()[1]["metadata"]
        self.assertEqual(record["labels"][self.label], first["metadata"]["labels"][self.label])
        self.assertIn(record["name"], self.kubectl("get", "controllerrevisions", "-l", "app=probe"))
        self.assertIn("calibrated sensor", self.kubectl("rollout", "history", self.target))
        self.assertIn("inline/probe", self.kubectl("rollout", "history", self.target, "--revision=1"))

        # Only the archived revision refers to the first module at reboot.
        update = {"metadata": {"annotations": {self.cause: "factory settings"}},
                  "spec": {"template": {"metadata": {"annotations": None, "labels": {"new": "yes"}},
                                        "spec": {"containers": [{"name": "sensor", "image": "embedded/echo:v2"}]}}}}
        self.kubectl("patch", self.target, "--type=merge", "-p", json.dumps(update))
        self.active("embedded/echo:v2")
        self.kubectl("wait", "--for=delete", "pod/" + first["metadata"]["name"], "--timeout=20s")
        self.assertEqual(set(self.history()), {1, 2})
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.active("embedded/echo:v2")
        self.assertIn("factory settings", self.kubectl("rollout", "history", self.target))
        self.kubectl("rollout", "undo", self.target, "--to-revision=1", "--dry-run=server")
        self.assertEqual(set(self.history()), {1, 2})
        self.active("embedded/echo:v2")

        self.kubectl("rollout", "undo", self.target)
        pod = self.active("inline/probe")
        restored = self.history()
        self.assertEqual(set(restored), {2, 3})
        self.assertEqual(restored[3]["metadata"]["uid"], record["uid"])
        self.assertNotIn("new", pod["metadata"]["labels"])
        self.assertEqual(pod["status"]["containerStatuses"][0]["imageID"],
                         "sha256:" + hashlib.sha256(module).hexdigest())
        self.kubectl("rollout", "undo", self.target, "--to-revision=2")
        self.active("embedded/echo:v2")
        self.kubectl("patch", self.target, "--type=merge", "-p", '{"spec":{"revisionHistoryLimit":0}}')
        self.kubectl("wait", "--for=delete", "controllerrevision/" + record["name"], "--timeout=15s")
        self.assertEqual(set(self.history()), {4})
        self.kubectl("rollout", "undo", self.target, "--to-revision=3", success=False)
        last = self.history()[4]["metadata"]["name"]
        self.kubectl("delete", self.target, "--timeout=15s")
        self.kubectl("wait", "--for=delete", "controllerrevision/" + last, "--timeout=15s")
        self.assertEqual(self.history(), {})
