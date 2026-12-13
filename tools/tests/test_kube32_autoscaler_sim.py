"""Exercise both autoscaling targets with a private API and actual Wasm usage."""

import base64
import json
from pathlib import Path

from kube32_under_test import REPO
from test_kube32_operations_sim import Simulator


class Autoscaling(Simulator):
    def get(self, target):
        return json.loads(self.kubectl("get", target, "-o", "json"))

    def wait(self, target, field, value):
        self.kubectl("wait", "--for=jsonpath={%s}=%s" % (field, value), target, "--timeout=55s", timeout=65)

    def test_cpu_statefulset(self):
        # app_main loops without imports. A 100m limit also supplies the
        # request, so one fully busy worker should exceed the 25% target.
        loop = bytes.fromhex("0061736d01000000 0105016000017f 03020100 070c01086170705f6d61696e0000"
                             " 0a0b01090003400c000b41000b")
        labels = {"app": "busy"}
        annotations = {"kube32.io/execution-budget": "off", "kube32.io/wasm-base64": base64.b64encode(loop).decode()}
        self.kubectl("create", "-f", "-", body={
            "apiVersion": "apps/v1", "kind": "StatefulSet", "metadata": {"name": "busy"},
            "spec": {"serviceName": "workers", "selector": {"matchLabels": labels},
                     "template": {"metadata": {"labels": labels, "annotations": annotations},
                                  "spec": {"terminationGracePeriodSeconds": 1,
                                           "containers": [{"name": "spin", "image": "wasm://inline/spin",
                                                           "resources": {"limits": {"memory": "16Ki", "cpu": "100m"}}}]}}}})
        self.wait("sts/busy", ".status.readyReplicas", 1)
        first = self.get("pod/busy-0")["metadata"]["uid"]
        self.kubectl("autoscale", "statefulset", "busy", "--min=1", "--max=2", "--cpu-percent=25")
        self.wait("hpa/busy", ".status.desiredReplicas", 2)
        self.wait("sts/busy", ".status.readyReplicas", 2)
        hpa = self.get("hpa/busy")
        self.assertEqual(hpa["apiVersion"], "autoscaling/v2")
        self.assertEqual(hpa["spec"]["scaleTargetRef"]["kind"], "StatefulSet")
        self.assertGreater(hpa["status"]["currentMetrics"][0]["resource"]["current"]["averageUtilization"], 25)
        self.assertEqual(first, self.get("pod/busy-0")["metadata"]["uid"])
        self.assertIn("StatefulSet/busy", self.kubectl("get", "hpa", "-A"))
        self.assertIn("SuccessfulRescale", self.kubectl("describe", "hpa", "busy"))
        self.kubectl("delete", "hpa/busy")
        self.assertEqual(self.get("sts/busy")["spec"]["replicas"], 2)
        self.kubectl("delete", "sts/busy")
        self.kubectl("wait", "--for=delete", "pod/busy-0", "pod/busy-1", "--timeout=20s")

    def test_memory_deployment(self):
        self.kubectl("apply", "-f", str(Path(REPO) / "examples/autoscaling.yaml"))
        workload, hpa = "deployment/echo-pool", "hpa/echo-pool"
        self.wait(workload, ".status.availableReplicas", 1)
        self.assertIn("70%", self.kubectl("get", "hpa"))
        for target, count in [("1Ki", 3), ("32Mi", 1)]:
            patch = {"spec": {"behavior": {"scaleUp": None, "scaleDown": {"stabilizationWindowSeconds": 0}},
                              "metrics": [{"type": "Resource", "resource": {"name": "memory",
                                           "target": {"type": "AverageValue", "averageValue": target}}}]}}
            self.kubectl("patch", hpa, "--type=merge", "-p", json.dumps(patch))
            self.wait(hpa, ".status.desiredReplicas", count)
            self.wait(workload, ".status.availableReplicas", count)
            self.assertEqual(self.get(workload)["spec"]["replicas"], count)
            obj = self.get(hpa)
            self.assertEqual(obj["metadata"]["generation"], obj["status"]["observedGeneration"])
            self.assertIn("averageValue", obj["status"]["currentMetrics"][0]["resource"]["current"])
            self.assertIn("memory:", self.kubectl("get", "hpa"))
        self.assertIn("SuccessfulRescale", self.kubectl("describe", hpa))
        self.kubectl("scale", workload, "--replicas=0")
        self.wait(hpa, ".status.desiredReplicas", 0)
        self.assertIn("ScalingDisabled", self.kubectl("describe", hpa))
