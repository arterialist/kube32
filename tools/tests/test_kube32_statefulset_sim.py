"""StatefulSet identity, revisions and retained Wasm storage with stock kubectl."""

import base64
import json
import urllib.parse
import urllib.request
from pathlib import Path

from kube32_under_test import REPO
from test_kube32_operations_sim import Simulator


class StatefulRecorders(Simulator):
    target = "sts/recorder"
    example = Path(REPO) / "examples/stateful"

    def get(self, target):
        return json.loads(self.kubectl("get", target, "-o", "json"))

    def active(self, n=0):
        name = f"recorder-{n}"
        self.kubectl("rollout", "status", self.target, "--timeout=25s")
        self.kubectl("wait", "--for=condition=Ready", "pod/" + name, "--timeout=20s")
        pod = self.get("pod/" + name)
        labels, spec = pod["metadata"]["labels"], pod["spec"]
        self.assertEqual(labels["statefulset.kubernetes.io/pod-name"], name)
        self.assertEqual(labels["apps.kubernetes.io/pod-index"], str(n))
        self.assertEqual(spec["hostname"], name)
        self.assertEqual(spec["subdomain"], "records")
        self.assertEqual(spec["volumes"][0]["persistentVolumeClaim"]["claimName"], "data-" + name)
        claim = self.get("pvc/data-" + name)
        self.assertEqual(claim["status"]["phase"], "Bound")
        self.assertEqual(claim["metadata"]["annotations"]["volume.kubernetes.io/selected-node"], spec["nodeName"])
        self.assertEqual(pod["metadata"]["annotations"]["kube32.io/volume-uid"], claim["metadata"]["uid"])
        self.assertFalse(claim["metadata"].get("ownerReferences"))
        return pod["metadata"]["uid"], claim["metadata"]["uid"], labels["controller-revision-hash"]

    def records(self, n=0):
        req = urllib.request.Request(f"http://127.0.0.1:{self.pod_port}/log",
                                     headers={"X-Kube32-Pod": f"default/recorder-{n}"})
        with urllib.request.urlopen(req, timeout=5) as response:
            return response.read().decode().splitlines()

    def scale(self, count):
        self.kubectl("scale", self.target, f"--replicas={count}")
        self.kubectl("wait", f"--for=jsonpath={{.status.readyReplicas}}={count}", self.target, "--timeout=25s")

    def test_headless_peer_calls(self):
        module = (Path(REPO) / "images/sd/svcprobe.wasm").read_bytes()
        labels = {"app": "peer"}
        service = {"apiVersion": "v1", "kind": "Service", "metadata": {"name": "peers"},
                   "spec": {"clusterIP": "None", "selector": labels, "ports": [{"port": 80, "targetPort": 8080}]}}
        self.kubectl("create", "-f", "-", body=service)
        workload = {
            "apiVersion": "apps/v1", "kind": "StatefulSet", "metadata": {"name": "peer"},
            "spec": {"serviceName": "peers", "replicas": 2, "ordinals": {"start": 4},
                     "selector": {"matchLabels": labels},
                     "template": {"metadata": {"labels": labels, "annotations": {
                         "kube32.io/wasm-base64": base64.b64encode(module).decode()}},
                         "spec": {"containers": [{"name": "probe", "image": "wasm://inline/svcprobe",
                                                  "securityContext": {"capabilities": {"add": ["SERVICE_CALL"]}},
                                                  "resources": {"limits": {"memory": "16Ki"}}}]}}}}
        self.kubectl("create", "-f", "-", body=workload)
        self.kubectl("rollout", "status", "sts/peer", "--timeout=25s")
        endpoints = self.get("endpoints/peers")
        self.assertEqual({a["hostname"] for s in endpoints["subsets"] for a in s["addresses"]}, {"peer-4", "peer-5"})
        slices = self.get("endpointslices")
        self.assertEqual({a["hostname"] for s in slices["items"] for a in s["endpoints"]}, {"peer-4", "peer-5"})

        def call(host):
            query = urllib.parse.urlencode({"u": f"http://{host}/hello"})
            req = urllib.request.Request(f"http://127.0.0.1:{self.pod_port}/call?{query}",
                                        headers={"X-Kube32-Pod": "default/peer-4"})
            with urllib.request.urlopen(req, timeout=5) as response:
                return json.load(response)

        answer = call("peer-5.peers.default.svc.cluster.local")
        self.assertEqual(answer["rc"], 200, answer)
        self.assertEqual(answer["body"].strip(), "hello from peer-5")
        self.assertEqual(call("peer-4.peers.default.svc")["rc"], -40)  # loop
        self.assertEqual(call("peer-6.peers.default.svc")["rc"], -2)   # absent
        self.kubectl("scale", "sts/peer", "--replicas=1")
        self.kubectl("wait", "--for=delete", "pod/peer-5", "--timeout=15s")
        self.assertEqual(call("peer-5.peers.default.svc.cluster.local.")["rc"], -2)

    def test_retained_ordinals(self):
        writer = json.loads((self.example / "recorder.json").read_text())["spec"]["template"]
        self.assertEqual(base64.b64decode(writer["metadata"]["annotations"]["kube32.io/wasm-base64"]),
                         (Path(REPO) / "images/sd/sdnote.wasm").read_bytes())
        self.kubectl("apply", "-f", str(self.example))
        first, volume, revision = self.active()
        self.assertIn("1/1", self.kubectl("get", "sts"))
        self.assertEqual(self.get(self.target)["status"]["currentRevision"], revision)
        self.assertIn("Record board starts", self.kubectl("rollout", "history", self.target))
        self.assertIn("sdnote", self.kubectl("rollout", "history", self.target, "--revision=1"))
        before = self.records()
        self.assertEqual(len(before), 1)

        self.scale(2)
        second, other, _ = self.active(1)
        self.assertNotEqual(volume, other)
        others = self.records(1)
        self.assertEqual(len(others), 1)
        self.scale(1)
        self.kubectl("wait", "--for=delete", "pod/recorder-1", "--timeout=15s")
        self.assertEqual(self.get("pvc/data-recorder-1")["metadata"]["uid"], other)
        self.assertEqual(self.active(), (first, volume, revision))

        # The next instance must use the earlier claim after a hard reset,
        # including when the ordinal was absent at the time of the reset.
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.assertEqual(self.active(), (first, volume, revision))
        self.assertEqual(self.records()[:-1], before)
        self.scale(2)
        replaced, same, _ = self.active(1)
        self.assertNotEqual(second, replaced)
        self.assertEqual(same, other)
        self.assertEqual(self.records(1)[:-1], others)

        canary = {"spec": {"updateStrategy": {"rollingUpdate": {"partition": 1}},
                           "template": {"metadata": {"labels": {"trial": "yes"}}}}}
        self.kubectl("patch", self.target, "--type=merge", "-p", json.dumps(canary))
        trial, same, updated = self.active(1)
        self.assertNotEqual(trial, replaced)
        self.assertEqual(same, other)
        self.assertNotEqual(updated, revision)
        self.assertEqual(self.active(), (first, volume, revision))
        self.kubectl("rollout", "undo", self.target, "--to-revision=1")
        self.kubectl("wait", "--for=jsonpath={.status.updateRevision}=" + revision, self.target, "--timeout=20s")
        # With a partition, rollout status only requires one matching
        # replica. The untouched ordinal already uses the original image.
        self.kubectl("wait", "--for=jsonpath={.status.updatedReplicas}=2", self.target, "--timeout=20s")
        self.assertEqual(self.active(1)[1:], (other, revision))
        self.assertNotIn("trial", self.get("pod/recorder-1")["metadata"]["labels"])
        self.assertEqual(len(self.records(1)), 4)

        self.kubectl("delete", self.target, "--timeout=20s")
        self.kubectl("wait", "--for=delete", "pod/recorder-0", "pod/recorder-1", "--timeout=20s")
        self.assertEqual({p["metadata"]["uid"] for p in self.get("pvc")["items"]}, {volume, other})
        self.kubectl("create", "-f", str(self.example / "recorder.json"))
        new, held, _ = self.active()
        self.assertNotEqual(new, first)
        self.assertEqual(held, volume)
        self.assertEqual(self.records()[:1], before)
