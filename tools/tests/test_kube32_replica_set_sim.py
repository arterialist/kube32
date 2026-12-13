"""Exercise the documented standalone ReplicaSet with stock kubectl."""

import json
import os
import time
import urllib.request

from kube32_under_test import REPO
from test_kube32_operations_sim import Simulator


class ReplicaSets(Simulator):
    example = os.path.join(REPO, "examples", "replica-set.yaml")
    target = "rs/echo-relays"

    def get(self, resource, *args):
        return json.loads(self.kubectl("get", resource, *args, "-o", "json"))

    def wait_for(self, key, count):
        self.kubectl("wait", "--for=jsonpath={.status.%s}=%d" % (key, count), self.target, "--timeout=20s")

    def check_counter(self, count):
        url = "http://127.0.0.1:%d/hello" % self.pod_port
        req = urllib.request.Request(url, headers={"X-Kube32-Pod": "default/existing"})
        with urllib.request.urlopen(req, timeout=5) as response:
            self.assertEqual(json.load(response)["requests"], count)

    def test_adopt_scale_and_orphan(self):
        k = self.kubectl
        dry = json.loads(k("create", "-f", self.example, "--dry-run=server", "-o", "json"))
        self.assertFalse(self.get("rs")["items"])
        original = {"apiVersion": "v1", "kind": "Pod", "metadata": {
            "name": "existing", "labels": {"app": "echo-relays"},
            "annotations": {"controller.kubernetes.io/pod-deletion-cost": "100"}},
            "spec": dry["spec"]["template"]["spec"]}
        pod = json.loads(k("create", "-f", "-", "-o", "json", body=original))
        k("wait", "--for=condition=Ready", "pod/existing", "--timeout=20s")
        self.check_counter(1)
        k("create", "-f", self.example)
        self.wait_for("availableReplicas", 2)
        first = self.get(self.target)
        self.assertEqual(first["status"]["fullyLabeledReplicas"], 1)
        self.assertEqual(self.get("pod/existing")["metadata"]["ownerReferences"][0]["uid"], first["metadata"]["uid"])
        self.assertIn("embedded/echo", k("get", "rs", "-o", "wide"))
        k("scale", self.target, "--current-replicas=2", "--replicas=1")
        self.wait_for("availableReplicas", 1)
        for p in self.get("pods")["items"]:
            if p["metadata"]["name"] != "existing":
                k("wait", "--for=delete", "pod/" + p["metadata"]["name"], "--timeout=15s")
        self.assertEqual([p["metadata"]["uid"] for p in self.get("pods")["items"]], [pod["metadata"]["uid"]])
        k("delete", self.target, "--cascade=orphan", "--timeout=20s")
        self.assertFalse(self.get("pod/existing")["metadata"].get("ownerReferences"))
        self.check_counter(2)
        k("create", "-f", self.example)
        self.wait_for("availableReplicas", 2)
        second = self.get(self.target)
        self.assertNotEqual(first["metadata"]["uid"], second["metadata"]["uid"])
        self.assertEqual(self.get("pod/existing")["metadata"]["ownerReferences"][0]["uid"], second["metadata"]["uid"])
        self.check_counter(3)
        k("delete", self.target, "--cascade=foreground", "--timeout=20s")
        self.assertFalse(self.get("pods")["items"])

    def test_release_and_reboot(self):
        k = self.kubectl
        k("create", "-f", self.example)
        self.wait_for("availableReplicas", 2)
        before = self.get("pods")["items"]
        selected = before[0]["metadata"]
        debug = "pod/" + selected["name"]
        k("label", debug, "app=debug", "--overwrite")
        deadline = time.monotonic() + 15
        while self.get(debug)["metadata"].get("ownerReferences"):
            self.assertLess(time.monotonic(), deadline, "ReplicaSet still controls the debug Pod")
            time.sleep(0.2)
        self.wait_for("availableReplicas", 2)
        self.assertEqual(len(self.get("pods")["items"]), 3)
        self.stop()
        self.start()
        self.wait_for("availableReplicas", 2)
        self.assertEqual(len(self.get("pods")["items"]), 3)
        k("delete", self.target, "--cascade=foreground", "--timeout=20s")
        self.assertEqual([p["metadata"]["uid"] for p in self.get("pods")["items"]], [selected["uid"]])
