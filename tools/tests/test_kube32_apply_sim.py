"""Real kubectl, including YAML input, field conflicts and journal replay."""

import json
import os
import tempfile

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

    def test_dry_run_all_apply_resources(self):
        # Let kubectl parse the same multi-document YAML operators use.
        # Supply the remaining kinds as individual JSON files, so every
        # manifest goes through discovery and server field validation.
        files = []
        for example in ("echo.yaml", "board-temperature.json", "replica-set.yaml", "stateful/recorder.json",
                        "indexed-job.json", "scheduled-job.json", "autoscaling.yaml", "board-quota.yaml",
                        "board-limits.yaml", "disruption-budget.yaml", "egress-policy.yaml", "local-volume/claim.json",
                        "namespace-observer.yaml", "mosaico-camera-device.yaml"):
            files.extend(("-f", os.path.join(REPO, "examples", example)))
        extra = [
            ("v1", "ConfigMap", {"data": {"zone": "west"}}),
            ("v1", "Secret", {"data": {"zone": "d2VzdA=="}}),
            ("v1", "Namespace", {"metadata": {"name": "test-stage", "labels": {"stage": "test"}}}),
            ("kube32.io/v1", "Checkpoint", {"spec": {"action": "Save", "podName": "echo"}}),
            ("kube32.io/v1", "FirmwareRollout", {"metadata": {"name": "firmware"},
                                                "spec": {"sha256": "0" * 64, "nodeTimeoutSeconds": 60}}),
        ]
        with tempfile.TemporaryDirectory() as tmp:
            for version, kind, fields in extra:
                path = os.path.join(tmp, kind + ".json")
                with open(path, "w") as out:
                    json.dump({"apiVersion": version, "kind": kind, "metadata": {"name": "sample"}, **fields}, out)
                files.extend(("-f", path))
            result = json.loads(self.kubectl("apply", "--server-side", "--dry-run=server", "--field-manager=verify",
                                             "--show-managed-fields", *files, "-o", "json"))
        self.assertEqual(len({obj["kind"] for obj in result["items"]}), 24)
        for obj in result["items"]:
            with self.subTest(kind=obj["kind"]):
                record, = obj["metadata"]["managedFields"]
                self.assertEqual((record["manager"], record["operation"]), ("verify", "Apply"))
                self.assertTrue(record["fieldsV1"])

    def test_fleet_and_site_manifests(self):
        def send(manager, file):
            return json.loads(self.kubectl("apply", "--server-side", "--field-manager", manager, "-f",
                                           os.path.join(REPO, "examples", file), "-o", "json"))

        fleet = send("fleet", "rolling-update.yaml")
        self.kubectl("rollout", "status", "deployment/echo-fleet", "--timeout=45s", timeout=50)
        site = send("site", "apply-site.yaml")
        self.assertGreater(site["metadata"]["generation"], fleet["metadata"]["generation"])
        self.kubectl("rollout", "status", "deployment/echo-fleet", "--timeout=45s", timeout=50)
        # kubectl counts available replicas. The old Pod can still be
        # serving its termination grace period when rollout status returns.
        self.kubectl("wait", "deployment/echo-fleet", "--timeout=20s",
                     '--for=jsonpath={.status.conditions[?(@.type=="Progressing")].reason}=NewReplicaSetAvailable')
        before = json.loads(self.kubectl("get", "pods", "-l", "app=echo-fleet", "-o", "json"))
        self.assertEqual(len(before["items"]), 3)
        for item in before["items"]:
            log = self.kubectl("logs", item["metadata"]["name"])
            self.assertIn("hello from the packing line", log)
        again = send("fleet", "rolling-update.yaml")
        self.assertEqual(again["metadata"]["generation"], site["metadata"]["generation"])
        self.assertEqual(again["spec"], site["spec"])
