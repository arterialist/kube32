"""Real kubectl, including YAML input, field conflicts and journal replay."""

import json
import os

from kube32_under_test import REPO
from test_kube32_operations_sim import Simulator


class ServerSideApply(Simulator):

    def apply(self, manager, body, *args, success=True):
        result = self.kubectl("apply", "--server-side", "--field-manager", manager, "--show-managed-fields",
                              "-f", "-", "-o", "json", *args, body=body, success=success)
        return json.loads(result) if success else result

    def test_live_deployment_and_scale(self):
        labels = {"app": "logger"}
        workload = {"apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "logger"},
                    "spec": {"replicas": 1, "selector": {"matchLabels": labels},
                             "template": {"metadata": {"labels": labels}, "spec": {"containers": [
                                 {"name": "app", "image": "wasm://embedded/echo",
                                  "resources": {"limits": {"memory": "8Ki"}},
                                  "env": [{"name": "PROJECT", "value": "iot"}]}]}}}}
        self.apply("fleet", workload)
        self.kubectl("rollout", "status", "deployment/logger", "--timeout=30s")
        local = {"apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "logger"},
                 "spec": {"template": {"spec": {"containers": [
                     {"name": "app", "env": [{"name": "FLOOR", "value": "4"}]}]}}}}
        updated = self.apply("site", local)
        container = updated["spec"]["template"]["spec"]["containers"][0]
        self.assertEqual({e["name"]: e["value"] for e in container["env"]}, {"PROJECT": "iot", "FLOOR": "4"})
        self.assertEqual("wasm://embedded/echo", container["image"])
        self.kubectl("scale", "deployment/logger", "--replicas=2")
        self.assertIn(".spec.replicas", self.apply("fleet", workload, success=False))
        del workload["spec"]["replicas"]
        resumed = self.apply("fleet", workload)
        self.assertEqual(2, resumed["spec"]["replicas"])
        del local["spec"]
        pruned = self.apply("site", local)
        self.assertEqual(pruned["spec"]["template"]["spec"]["containers"][0]["env"],
                         [{"name": "PROJECT", "value": "iot"}])
        self.kubectl("rollout", "status", "deployment/logger", "--timeout=30s")
        ready = json.loads(self.kubectl("get", "deployment/logger", "-o", "json"))["status"]
        self.assertEqual(2, ready["readyReplicas"])

    def test_ownership_survives_reboot(self):
        obj = {"apiVersion": "v1", "kind": "ConfigMap", "metadata": {"name": "sensor"},
               "data": {"mode": "low", "bus": "i2c"}}
        first = self.apply("installer", obj)
        self.assertEqual(first["metadata"]["resourceVersion"], self.apply("installer", obj)["metadata"]["resourceVersion"])
        edit = dict(obj, data={"mode": "high"})
        self.assertIn("installer", self.apply("ops", edit, success=False))
        preview = self.apply("ops", edit, "--force-conflicts", "--dry-run=server")
        self.assertEqual(preview["data"], {"mode": "high", "bus": "i2c"})
        self.stop()
        self.start()
        self.assertIn(".data.mode", self.apply("ops", edit, success=False))
        forced = self.apply("ops", edit, "--force-conflicts")
        self.assertEqual(first["metadata"]["uid"], forced["metadata"]["uid"])
        self.assertEqual(len(forced["metadata"]["managedFields"]), 2)
        self.kubectl("patch", "configmap/sensor", "--type=merge", "--field-manager=repair",
                     "-p", '{"data":{"mode":"test"}}')
        self.assertIn("repair", self.apply("ops", edit, success=False))
        del obj["data"]
        kept = self.apply("installer", obj)
        self.assertEqual(kept["data"], {"mode": "test"})

    def test_yaml_file(self):
        path = os.path.join(REPO, "examples", "replica-set.yaml")
        opts = ("apply", "--server-side", "--field-manager=lab", "-f", path, "-o", "json")
        plan = json.loads(self.kubectl(*opts, "--dry-run=server", "--show-managed-fields"))
        self.assertEqual(plan["metadata"]["managedFields"][0]["manager"], "lab")
        self.assertFalse(json.loads(self.kubectl("get", "rs", "-o", "json"))["items"])
        created = json.loads(self.kubectl(*opts))
        self.assertEqual(created["kind"], "ReplicaSet")
        self.kubectl("wait", "--for=jsonpath={.status.readyReplicas}=%d" % plan["spec"]["replicas"],
                     "rs/" + created["metadata"]["name"], "--timeout=30s")
        self.assertEqual(created["metadata"]["uid"], json.loads(self.kubectl(*opts))["metadata"]["uid"])

    def test_fleet_and_site_manifests(self):
        def send(manager, file):
            return json.loads(self.kubectl("apply", "--server-side", "--field-manager", manager, "-f",
                                           os.path.join(REPO, "examples", file), "-o", "json"))

        fleet = send("fleet", "rolling-update.yaml")
        site = send("site", "apply-site.yaml")
        self.assertGreater(site["metadata"]["generation"], fleet["metadata"]["generation"])
        self.kubectl("rollout", "status", "deployment/echo-fleet", "--timeout=45s")
        before = json.loads(self.kubectl("get", "pods", "-l", "app=echo-fleet", "-o", "json"))
        self.assertEqual(len(before["items"]), 3)
        for item in before["items"]:
            log = self.kubectl("logs", item["metadata"]["name"])
            self.assertIn("hello from the packing line", log)
        again = send("fleet", "rolling-update.yaml")
        self.assertEqual(again["metadata"]["generation"], site["metadata"]["generation"])
        self.assertEqual(again["spec"], site["spec"])
