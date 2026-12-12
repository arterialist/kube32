"""
Kube32 Cluster Tests: Node Reboot and Rejoin Recovery
Verifies ephemeral lease re-establishment, state recovery, and cluster rejoin
after an abrupt node reboot or power outage.
"""

import json
import signal
import urllib.request
from tests.integration.framework import BaseTestCase, HTTPClient, skip_missing
from tests.integration.cluster_harness import ClusterHarness, node_ready_condition


class TestRebootRecovery(BaseTestCase):
    def setUp(self):
        super().setUp()
        self.harness = ClusterHarness(base_api_port=16843, base_ipc_port=17800)

    def tearDown(self):
        self.harness.teardown()
        super().tearDown()

    def test_worker_partition_withdraws_readiness(self):
        """A suspended worker stops receiving traffic before the Pod is evicted."""
        if not hasattr(signal, "SIGSTOP"):
            skip_missing("requires process suspension")
            return
        cp = self.harness.start_control_plane(name="cp-link", lease_interval_ms=500, not_ready_timeout_ms=2000, ingress_port=16943,
                                              eviction_timeout_ms=60000, reconcile_interval_ms=200)
        worker = self.harness.start_worker("link-worker", 1, cp, lease_interval_ms=500, pod_port=17943)
        api = HTTPClient(cp.api_url, default_timeout=3.0)
        ns = "/api/v1/namespaces/default/"
        labels = {"app": "link"}
        dep = "/apis/apps/v1/namespaces/default/deployments"
        template = {"metadata": {"labels": labels}, "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo"}]}}
        self.assertEqual(api.post(dep, body={"apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "link"},
                          "spec": {"replicas": 1, "selector": {"matchLabels": labels}, "template": template}}).status_code, 201)
        self.assertEqual(api.post(ns + "services", body={"apiVersion": "v1", "kind": "Service", "metadata": {"name": "link"},
                          "spec": {"selector": labels, "ports": [{"port": 80}]}}).status_code, 201)
        route = {"service": {"name": "link", "port": {"number": 80}}}
        self.assertEqual(api.post("/apis/networking.k8s.io/v1/namespaces/default/ingresses", body={
            "apiVersion": "networking.k8s.io/v1", "kind": "Ingress", "metadata": {"name": "link"},
            "spec": {"defaultBackend": route}}).status_code, 201)
        ingress = HTTPClient("http://127.0.0.1:16943", default_timeout=3)
        ep = "/apis/discovery.k8s.io/v1/namespaces/default/endpointslices/link"

        def observed(available):
            pods = api.get(ns + "pods").json()["items"]
            if len(pods) != 1 or pods[0]["spec"].get("nodeName") != worker.name:
                return None
            pod = pods[0]
            conditions = pod.get("status", {}).get("conditions", [])
            ready = next((c for c in conditions if c.get("type") == "Ready"), {})
            if ready.get("status") != ("True" if available else "False"):
                return None
            if not available and ready.get("reason") != "NodeNotReady":
                return None
            if available and ready.get("reason") == "NodeNotReady":
                return None
            status = api.get(dep + "/link").json().get("status", {})
            if status.get("readyReplicas", 0) != int(available):
                return None
            endpoints = api.get(ep).json().get("endpoints", [])
            if len(endpoints) != 1 or endpoints[0]["conditions"].get("ready") != available:
                return None
            return pod["metadata"]["uid"], pod["status"]["containerStatuses"][0]["restartCount"]

        original = self.wait_for_condition(lambda: observed(True), timeout=15, description="ready Service endpoint")
        self.assertEqual(ingress.get("/before").json()["requests"], 1)
        worker.process.send_signal(signal.SIGSTOP)
        try:
            lost = self.wait_for_condition(lambda: observed(False), timeout=25, description="unready endpoint during lease loss")
            self.assertEqual(lost, original)
            unavailable = ingress.get("/offline")
            self.assertEqual(unavailable.status_code, 503)
            self.assertIn("no ready pod", str(unavailable.json()))
        finally:
            worker.process.send_signal(signal.SIGCONT)
        back = self.wait_for_condition(lambda: observed(True), timeout=20, description="ready endpoint after reconnect")
        self.assertEqual(back, original)
        self.assertEqual(ingress.get("/after").json()["requests"], 2)

    def test_worker_node_reboot_and_rejoin(self):
        """Node abruptly rebooted re-registers, renews lease, and restores Ready=True condition."""
        cp = self.harness.start_control_plane(
            name="cp-reboot-0",
            lease_interval_ms=500,
            not_ready_timeout_ms=2000,
            eviction_timeout_ms=5000,
            reconcile_interval_ms=200
        )
        worker = self.harness.start_worker("worker-reboot-1", 1, cp, lease_interval_ms=500)

        # Confirm initial Ready condition
        def ready(status, reason=None):
            cond = node_ready_condition(cp.api_url, worker.name)
            ok = cond and cond.get("status") == status and (reason is None or cond.get("reason") == reason)
            return cond if ok else None
        self.wait_for_condition(lambda: ready("True"), timeout=10.0, description="node Ready=True")

        # A pod on the worker, running before the reboot
        pod = {"apiVersion": "v1", "kind": "Pod", "metadata": {"name": "survivor", "namespace": "default"},
               "spec": {"nodeName": worker.name, "containers": [{"name": "echo", "image": "wasm://embedded/echo"}]}}
        req = urllib.request.Request(f"{cp.api_url}/api/v1/namespaces/default/pods", data=json.dumps(pod).encode(),
                                     headers={"Content-Type": "application/json"}, method="POST")
        urllib.request.urlopen(req, timeout=5.0).read()

        def container(running_since=None):
            with urllib.request.urlopen(f"{cp.api_url}/api/v1/namespaces/default/pods/survivor", timeout=2.0) as resp:
                status = json.loads(resp.read().decode()).get("status", {})
            cs = (status.get("containerStatuses") or [{}])[0]
            started = cs.get("state", {}).get("running", {}).get("startedAt")
            if not started or (running_since and started <= running_since):
                return None
            return status, cs
        before, before_cs = self.wait_for_condition(container, timeout=15.0, description="pod running on the worker")
        self.assertEqual(before_cs.get("restartCount"), 0)

        # Simulate abrupt reboot: kill worker
        self.harness.kill_node(worker.name)

        # Lease expiry (at least 15 s) turns the condition to Unknown
        unknown = self.wait_for_condition(lambda: ready("Unknown"), timeout=25.0, interval=0.5, description="node Ready=Unknown")

        # Reboot / restart the worker
        rebooted = self.harness.restart_node(worker.name, cp, lease_interval_ms=500)
        self.assertTrue(rebooted.is_alive())

        # The kubelet heartbeat renews the lease and restores Ready=True,
        # which changed when the kubelet came back
        back = self.wait_for_condition(lambda: ready("True", "KubeletReady"), timeout=15.0, description="node Ready=True after restart")
        self.assertGreaterEqual(back.get("lastTransitionTime", ""), unknown.get("lastTransitionTime"))

        # The node restart restarted the container: counted, startTime kept,
        # and the container the reboot ended is the last state
        after, after_cs = self.wait_for_condition(lambda: container(before_cs["state"]["running"]["startedAt"]), timeout=15.0,
                                                  description="pod running again after the reboot")
        self.assertEqual(after_cs.get("restartCount"), 1)
        self.assertEqual(after.get("startTime"), before.get("startTime"))
        last = after_cs.get("lastState", {}).get("terminated", {})
        self.assertEqual(last.get("reason"), "ContainerStatusUnknown")
        self.assertEqual(last.get("startedAt"), before_cs["state"]["running"]["startedAt"])
