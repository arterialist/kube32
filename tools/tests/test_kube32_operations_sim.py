"""Operator workflows using a real kubectl and a private, disposable simulator."""

import json
import os
import shutil
import subprocess
import tempfile
import time
import unittest
import urllib.request

from kube32_under_test import find_sim, free_port


@unittest.skipUnless(find_sim() and shutil.which("kubectl"), "requires kube32-sim and kubectl")
class Operations(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="kube32-operations-")
        self.addCleanup(tmp.cleanup)
        self.env = dict(os.environ, KUBECONFIG=os.path.join(tmp.name, "kubeconfig"), HOME=tmp.name)
        self.env.pop("KUBE32_API_TOKEN", None)
        self.port = free_port()
        self.api = "http://127.0.0.1:%d" % self.port
        self.log = open(os.path.join(tmp.name, "sim.log"), "w+b")
        self.addCleanup(self.log.close)
        self.command = [find_sim(), "--role", "standalone", "--workers", "", "--port", str(self.port),
                        "--ipc-port", str(free_port()), "--pod-port", str(free_port()), "--reconcile-interval", "200",
                        "--enable-flash", "--data-dir", os.path.join(tmp.name, "data")]
        self.start()

    def start(self):
        self.sim = subprocess.Popen(self.command, env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        self.addCleanup(self.stop)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline and self.sim.poll() is None:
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
        self.sim.terminate()
        try:
            self.sim.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.sim.kill()
            self.sim.wait()

    def kubectl(self, *args, body=None, success=True):
        result = subprocess.run(["kubectl", "--server", self.api, *args], env=self.env, text=True,
                                capture_output=True, input=json.dumps(body) if body else None, timeout=35)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result.stdout + result.stderr if not success else result.stdout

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
