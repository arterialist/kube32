"""Namespaced access through the stock TLS client, including live revocation."""

import base64
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
from pathlib import Path
import ssl
import threading
import time
import unittest
import urllib.error
import urllib.request

from test_kube32_operations_sim import Simulator


class ServiceAccountAccess(Simulator):
    admin = "test-api-board-administrator"
    extra_args = ("--tls", "--token", admin)
    accounts = "/api/v1/namespaces/default/serviceaccounts"
    config = "/api/v1/namespaces/default/configmaps"

    def setUp(self):
        super().setUp()
        der = Path(self.env["HOME"], "data/kube32/tls/cert.der")
        if not der.is_file():
            if b"[TLS] off: this build has no TLS" in Path(self.log.name).read_bytes():
                self.skipTest("simulator built without OpenSSL")
            self.fail("TLS simulator did not persist its certificate")
        self.ca = ssl.DER_cert_to_PEM_cert(der.read_bytes())
        self.tls = ssl.create_default_context(cadata=self.ca)
        self.plain = self.api
        self.api = self.api.replace("http://", "https://")
        self.client(self.admin)
        self.kubectl("create", "sa", "observer")

    def client(self, token, *, namespace=None):
        # Keep issued credentials off command lines and out of test logs.
        config = Path(self.env["KUBECONFIG"])
        config.touch(mode=0o600)
        context = {"cluster": "lab", "user": "actor"}
        user = {"token": token}
        if namespace:
            context["namespace"] = namespace
            private = config.parent / "token"
            private.touch(mode=0o600)
            private.write_text(token + "\n")
            user = {"tokenFile": private.name}
        config.write_text(json.dumps({
            "apiVersion": "v1", "kind": "Config", "current-context": "test",
            "clusters": [{"name": "lab", "cluster": {"server": self.api, "tls-server-name": "kube32-apiserver",
                          "certificate-authority-data": base64.b64encode(self.ca.encode()).decode()}}],
            "users": [{"name": "actor", "user": user}],
            "contexts": [{"name": "test", "context": context}],
        }))

    def request(self, path, token, status=200, *, method="GET", body=None, plain=False, stream=False):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request((self.plain if plain else self.api) + path, method=method, data=data,
                                     headers={"Authorization": "Bearer " + token, "Content-Type": "application/json"})
        try:
            response = urllib.request.urlopen(req, context=self.tls, timeout=10)
        except urllib.error.HTTPError as e:
            response = e
        if stream:
            self.addCleanup(response.close)
            self.assertEqual(response.status, status)
            return response
        with response:
            self.assertEqual(response.status, status, f"{method} {path}")
            return response.read()

    def test_observer(self):
        self.kubectl("create", "configmap", "calibration", "--from-literal=offset=7")
        self.kubectl("create", "configmap", "private")
        self.kubectl("create", "role", "inspect", "--verb=get,list,watch", "--resource=configmaps",
                     "--resource-name=calibration")
        self.kubectl("create", "role", "monitor", "--verb=get,list,watch", "--resource=pods,deployments.apps")
        token = self.kubectl("create", "token", "observer", "--duration=10m").strip()
        self.assertTrue(token)
        self.request(self.config, token, 403)
        self.client(token)
        who = json.loads(self.kubectl("auth", "whoami", "-o", "json"))["status"]["userInfo"]
        self.assertEqual(who["username"], "system:serviceaccount:default:observer")
        self.assertIn("system:serviceaccounts:default", who["groups"])
        self.assertIn("no", self.kubectl("auth", "can-i", "get", "pods", success=False))
        self.client(self.admin)
        for name in ("inspect", "monitor"):
            self.kubectl("create", "rolebinding", name, "--role", name, "--serviceaccount=default:observer")
        self.assertIn("Role/monitor", self.kubectl("get", "rolebinding", "-o", "wide"))
        self.client(token)
        self.assertEqual(self.kubectl("auth", "can-i", "list", "pods").strip(), "yes")
        self.assertIn("deployments", self.kubectl("auth", "can-i", "--list"))
        self.assertIn("no", self.kubectl("auth", "can-i", "get", "pods", "--subresource=log", success=False))
        self.assertIn("no", self.kubectl("auth", "can-i", "list", "pods", "-n", "lab", success=False))
        self.assertEqual(json.loads(self.kubectl("get", "pods", "-o", "json"))["items"], [])
        self.assertEqual(self.kubectl("get", "cm", "calibration", "-o", "jsonpath={.data.offset}"), "7")
        self.assertIn("Forbidden", self.kubectl("get", "cm", "private", success=False))
        self.assertIn("Forbidden", self.kubectl("get", "pods", "-A", success=False))
        self.assertIn("lacks permission", self.kubectl("create", "token", "observer", success=False))
        self.assertIn("Forbidden", self.kubectl("delete", "cm", "calibration", success=False))
        for path in [self.config, self.config + "?watch=1", self.config + "/calibration?watch=true",
                     self.config + "?fieldSelector=metadata.name%21%3Dprivate", "/api/v1/nodes", "/metrics",
                     "/api/v1/namespaces/default/secrets", "/api/v1/namespaces/default/pods/p/log",
                     "/api/v1/namespaces/default/pods/p/status", "/api/v1/namespaces/default/pods/p/log?watch=1"]:
            self.request(path, token, 403)
        selected = self.config + "?fieldSelector=metadata.name%3Dcalibration"
        items = json.loads(self.request(selected, token))["items"]
        self.assertEqual([i["metadata"]["name"] for i in items], ["calibration"])
        stream = self.request(selected + "&watch=true", token, stream=True)
        self.assertEqual(json.loads(stream.readline())["type"], "ADDED")
        self.client(self.admin)
        self.kubectl("delete", "rolebinding", "inspect")
        self.assertFalse(stream.read(), "Revoked watch must close")
        self.request(self.config + "/calibration", token, 403)
        self.request("/api/v1/namespaces/default/pods", token)
        self.kubectl("delete", "sa", "observer")
        self.kubectl("create", "sa", "observer")
        self.request("/api/v1/namespaces/default/pods", token, 401)
        self.assertNotIn(token.encode(), Path(self.log.name).read_bytes())

    def test_binding_and_expiry(self):
        self.kubectl("create", "secret", "generic", "session")
        token = self.kubectl("create", "token", "observer", "--bound-object-kind=Secret",
                             "--bound-object-name=session").strip()
        self.request("/api", token)
        self.request("/api", token, 401, plain=True)
        self.kubectl("delete", "secret", "session")
        self.kubectl("create", "secret", "generic", "session")
        self.request("/api", token, 401)
        self.assertIn("audience", self.kubectl("create", "token", "observer", "--audience=other", success=False))
        short = self.kubectl("create", "token", "observer", "--duration=2s").strip()
        self.request("/api", short)
        time.sleep(2.1)
        self.request("/api", short, 401)
        endpoint = self.accounts + "/observer/token"
        self.request(endpoint, self.admin, 403, method="POST", body={"spec": {}}, plain=True)
        self.request(endpoint + "?dryRun=All", self.admin, 400, method="POST", body={"spec": {}})
        token = self.kubectl("create", "token", "observer").strip()
        self.sim.kill()
        self.sim.wait(timeout=10)
        self.start()
        self.plain = self.api
        self.api = self.api.replace("http://", "https://")
        self.client(self.admin)
        self.request("/api", token, 401)
        self.assertIn("observer", self.kubectl("get", "serviceaccounts"))

    def test_operator_manifest(self):
        manifest = str(Path(__file__).resolve().parents[2] / "examples/namespace-observer.yaml")
        self.kubectl("create", "namespace", "plant")
        self.kubectl("apply", "-n", "plant", "-f", manifest)
        self.kubectl("apply", "-n", "plant", "-f", manifest)
        self.kubectl("create", "deployment", "echo", "-n", "plant", "--image=embedded/echo")
        self.kubectl("rollout", "status", "deployment/echo", "-n", "plant", "--timeout=30s")
        token = self.kubectl("create", "token", "board-observer", "-n", "plant", "--duration=15m").strip()
        self.client(token, namespace="plant")
        self.assertIn("board-observer", self.kubectl("auth", "whoami"))
        self.assertIn("echo", self.kubectl("get", "deployments,replicasets,pods"))
        self.assertIn("REVISION", self.kubectl("rollout", "history", "deployment/echo", "-n", "plant"))
        # Readiness and the log mirror use separate writes. A rollout
        # completes when its Pods are available, independent of log delivery.
        deadline = time.monotonic() + 10
        while True:
            logs = self.kubectl("logs", "-n", "plant", "deployment/echo")
            if logs or time.monotonic() >= deadline:
                break
            time.sleep(0.1)
        self.assertIn("echo pod init", logs)
        self.assertIn("Forbidden", self.kubectl("get", "secrets", "-n", "plant", success=False))
        self.assertIn("Forbidden", self.kubectl("get", "pods", "-n", "default", success=False))
        self.assertIn("Forbidden", self.kubectl("scale", "deployment/echo", "-n", "plant", "--replicas=2", success=False))
        self.client(self.admin)
        self.kubectl("delete", "deployment/echo", "-n", "plant")
        self.kubectl("delete", "-n", "plant", "-f", manifest)
        self.request("/api", token, 401)

    def test_concurrent_tls_discovery(self):
        # Legacy clients open one HTTPS connection per API group.
        # Queue pressure must never send plain HTTP before a handshake.
        paths = ["/api/v1", "/apis/apps/v1", "/apis/batch/v1", "/apis/rbac.authorization.k8s.io/v1"] * 4
        barrier = threading.Barrier(len(paths), timeout=10)

        def discover(path):
            barrier.wait()
            reply = json.loads(self.request(path, self.admin))
            self.assertEqual(reply["kind"], "APIResourceList")

        with ThreadPoolExecutor(max_workers=len(paths)) as pool:
            list(pool.map(discover, paths))

    def test_discovery_and_lists_share_one_tls_session(self):
        sample = "kube32" * 512
        for i in range(12):
            self.request(self.config, self.admin, 201, method="POST", body={
                "metadata": {"name": f"sample-{i}"}, "data": {"sample": sample},
            })
        api = http.client.HTTPSConnection("127.0.0.1", self.port, context=self.tls, timeout=10)
        self.addCleanup(api.close)
        api.connect()
        session = api.sock
        v2 = "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList"
        table = "application/json;as=Table;v=v1;g=meta.k8s.io"
        for path, accept, kind in [
            ("/api", v2, "APIGroupDiscoveryList"),
            ("/apis", v2, "APIGroupDiscoveryList"),
            (self.config, "application/json", "ConfigMapList"),
            (self.config + "?limit=3", table, "Table"),
            ("/api", "application/json", "APIVersions"),
        ]:
            api.request("GET", path, headers={"Authorization": "Bearer " + self.admin, "Accept": accept})
            response = api.getresponse()
            self.assertEqual(response.status, 200)
            self.assertEqual(response.getheader("Content-Type"), accept)
            self.assertEqual(response.getheader("Vary"), "Accept")
            self.assertTrue(response.chunked)
            obj = json.loads(response.read())
            self.assertEqual(obj["kind"], kind)
            if kind == "ConfigMapList":
                self.assertEqual([cm["data"]["sample"] for cm in obj["items"]], [sample] * 12)
            if kind == "Table":
                self.assertEqual(len(obj["rows"]), 3)
                self.assertTrue(obj["metadata"]["continue"])
            self.assertIs(api.sock, session)
