#!/usr/bin/env python3
"""Exercise two ESP-IDF firmware images in Espressif QEMU on an isolated network."""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import http.client
import json
import os
import re
from pathlib import Path
import secrets
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import zlib

API_PORT = 6443
POD_PORT = 27000
INGRESS_PORT = 28080
DEPLOYMENTS = "/apis/apps/v1/namespaces/default/deployments"
REPLICA_SETS = "/apis/apps/v1/namespaces/default/replicasets"
PODS = "/api/v1/namespaces/default/pods"
BUDGETS = "/apis/policy/v1/namespaces/default/poddisruptionbudgets"
NAMESPACES = "/api/v1/namespaces"


def request(path, method="GET", body=None, *, pod=None, port=API_PORT, text=False, starting=False, expected=None,
            strategic=False, apply=False):
    if pod:
        port = POD_PORT
    headers = {"X-Kube32-Pod": "default/" + pod} if pod else {}
    if body is not None:
        headers["Content-Type"] = "application/json"
        if method == "PATCH":
            headers["Content-Type"] = "application/json-patch+json" if isinstance(body, list) else "application/merge-patch+json"
            if strategic:
                headers["Content-Type"] = "application/strategic-merge-patch+json"
            if apply:
                headers["Content-Type"] = "application/apply-patch+yaml"
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    try:
        conn.request(method, path, json.dumps(body) if body is not None else None, headers)
        response = conn.getresponse()
        data = response.read()
        if starting and response.status in (404, 502, 503, 504):
            return None
        accepted = (expected,) if isinstance(expected, int) else expected
        if not (response.status in accepted if accepted else 200 <= response.status < 300):
            raise RuntimeError(f"{method} {path} returned {response.status}: {data[:600]!r}")
        if expected == 429 and response.getheader("Retry-After") != "1":
            raise RuntimeError("A blocked eviction must tell drain when to retry")
        if text:
            return data.decode("ascii")
        return json.loads(data) if data and method != "DELETE" else None
    finally:
        conn.close()


def check_list_watch(maps):
    select = "labelSelector=ring%3Dpilot"
    for name in ("probe-a", "probe-b"):
        request(maps, "POST", {"apiVersion": "v1", "kind": "ConfigMap",
                               "metadata": {"name": name, "labels": {"ring": "pilot"}}})
    first = request(maps + "?limit=1&" + select)
    rv = first["metadata"]["resourceVersion"]
    path = maps + "/probe-b"
    moved = request(path, "PATCH", {"metadata": {"labels": {"ring": "other"}}})
    second = request(maps + "?limit=1&" + select + "&continue=" + first["metadata"]["continue"])
    if (second["metadata"]["resourceVersion"] != rv or len(second["items"]) != 1 or
            second["items"][0]["metadata"]["name"] != "probe-b" or
            second["items"][0]["metadata"]["labels"]["ring"] != "pilot"):
        raise RuntimeError("A paginated list lost its initial snapshot")
    returned = request(path, "PATCH", {"metadata": {"labels": {"ring": "pilot"}}})
    lines = request(maps + "?watch=1&timeoutSeconds=2&" + select + "&resourceVersion=" + rv, text=True).splitlines()
    events = [json.loads(line) for line in lines]
    expected = [("DELETED", moved["metadata"]["resourceVersion"]), ("ADDED", returned["metadata"]["resourceVersion"])]
    if [(e["type"], e["object"]["metadata"]["resourceVersion"]) for e in events] != expected:
        raise RuntimeError(f"Unexpected selector watch events: {lines[:3]}")
    for name in ("probe-a", "probe-b"):
        request(maps + "/" + name, "DELETE")
    print("S3 list snapshot and watch replay across a selector change passed", flush=True)


def check_quota(control, recovered=False):
    path = NAMESPACES + "/sampling"
    pods = path + "/pods"
    quotas = path + "/resourcequotas"
    gpio = "requests.esp32.io/gpio"
    record = path + "/configmaps/session"
    hold = ["sampling.example.org/archive"]

    def sample(name, resource):
        return {"kind": "Pod", "apiVersion": "v1", "metadata": {"name": name}, "spec": {
            "nodeSelector": {"kubernetes.io/hostname": "disconnected"},
            "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                            "resources": {"limits": {resource: "1"}}}]}}

    if not recovered:
        request(NAMESPACES, "POST", {"metadata": {"name": "sampling"}})
        request(path + "/configmaps", "POST", {"metadata": {"name": "session", "finalizers": hold}})
        request(record, "DELETE", expected=202)
        request(path + "/limitranges", "POST", {"metadata": {"name": "tiny"}, "spec": {
            "limits": [{"type": "Container", "max": {"memory": "32Ki"}, "defaultRequest": {"memory": "16Ki"}}]}})
        request(quotas, "POST", {"metadata": {"name": "board"}, "spec": {
            "hard": {gpio: "1", "requests.memory": "256Ki", "pods": "2"}}})
        request(pods, "POST", sample("first", "esp32.io/gpio-5"), expected=201)
    resources = request(pods + "/first")["spec"]["containers"][0]["resources"]
    if resources["requests"]["memory"] != "16Ki" or resources["limits"]["memory"] != "32Ki":
        raise RuntimeError(f"Missing memory defaults on the S3: {resources}")
    large = sample("large", "esp.io/gpio")
    large["spec"]["containers"][0]["resources"]["limits"]["memory"] = "33Ki"
    rejected = request(pods, "POST", large, expected=403)
    if "LimitRange tiny" not in rejected.get("message", ""):
        raise RuntimeError(f"Missing memory limit on the S3: {rejected}")
    blocked = request(pods, "POST", sample("next", "esp.io/gpio"), expected=403)
    if blocked.get("reason") != "Forbidden" or gpio not in blocked.get("message", ""):
        raise RuntimeError(f"Unexpected quota response: {blocked}")
    wait_for("one reserved GPIO on the S3", lambda: request(quotas + "/board")["status"]["used"][gpio] == "1", control)
    if recovered:
        saved = request(record)["metadata"]
        if saved.get("finalizers") != hold or saved.get("deletionGracePeriodSeconds") != 0:
            raise RuntimeError(f"Lost a pending deletion across power loss: {saved}")
        request(record, "PATCH", {"metadata": {"uid": saved["uid"], "finalizers": []}})
        request(record, expected=404)
        print("S3 recovered and completed a pending finalizer after power loss", flush=True)
        request(pods + "/first", "DELETE")
        request(pods, "POST", sample("next", "esp.io/gpio"), expected=201)
        request(path, "DELETE", expected=202)
        wait_for("the S3 to release the sampling quota", lambda: not request(quotas)["items"], control)
        print("S3 recovered memory defaults, enforced the GPIO quota and released it on Pod deletion", flush=True)


def begin_namespace_cleanup():
    path = NAMESPACES + "/retired"
    item = {"kind": "ConfigMap", "apiVersion": "v1", "metadata": {"name": "offsets"}}
    request(path + "/configmaps", "POST", item, expected=404)
    ns = request(NAMESPACES, "POST", {
        "kind": "Namespace", "apiVersion": "v1", "metadata": {"name": "retired"},
        "spec": {"finalizers": ["test.kube32.io/archive"]},
    })
    request(path + "/configmaps", "POST", item)
    request(path, "DELETE", expected=202)
    return ns["metadata"]["uid"]


def finish_namespace_cleanup(control, uid):
    path = NAMESPACES + "/retired"
    request(path + "/configmaps", "POST", {"metadata": {"name": "new"}}, expected=403)

    def archive_ready():
        ns = request(path)
        if ns["metadata"]["uid"] != uid or ns["status"]["phase"] != "Terminating":
            raise RuntimeError("Namespace deletion intent was lost after a restart")
        return ns if ns["spec"]["finalizers"] == ["test.kube32.io/archive"] else None

    ns = wait_for("the S3 to remove a terminating namespace's content", archive_ready, control)
    request(path + "/configmaps/offsets", expected=404)
    ns["spec"]["finalizers"] = []
    request(path + "/finalize", "PUT", ns)
    wait_for("Namespace finalization", lambda: not request(NAMESPACES + "?fieldSelector=metadata.name%3Dretired")["items"], control)
    new = request(NAMESPACES, "POST", {"metadata": {"name": "retired"}})
    if new["metadata"]["uid"] == uid or request(path + "/configmaps")["items"]:
        raise RuntimeError("Recreated Namespace retained an old identity or content")
    print("S3 recovered Namespace deletion, held the finalizer and reused the name cleanly", flush=True)


@contextlib.contextmanager
def process(name, command, work):
    log = work / (name + ".log")
    serial = work / (name + ".uart")
    command = command + ["-serial", "stdio"]
    with log.open("wb") as output, serial.open("wb") as uart:
        child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=uart, stderr=output, cwd=work)
        try:
            yield child
            console = serial.read_text(errors="replace")
            if "[TEST] FreeRTOS task handoff passed" not in console:
                raise RuntimeError(f"Missing {name} task handoff result")
            for line in console.splitlines():
                if "[FIRMWARE]" in line or "[BLOBS]" in line or "[STORE] journal" in line or "[TEST]" in line:
                    print(name, line, flush=True)
            for marker in ("Guru Meditation", "panic'ed", "abort() was called", "Rebooting...", "watchdog got triggered"):
                configured = any(ok in console for ok in ("K32_OK token stored, rebooting", "K32_OK API trust stored, rebooting"))
                if marker in console and not (marker == "Rebooting..." and configured):
                    raise RuntimeError(f"{name} reported {marker}")
        except BaseException:
            if serial.exists():
                uart = serial.read_text(errors="replace")
                print("\n".join(uart.splitlines()[-80:]), file=sys.stderr)
            print(f"Last lines from {name}", file=sys.stderr)
            print("\n".join(log.read_text(errors="replace").splitlines()[-65:]), file=sys.stderr)
            raise
        finally:
            child.stdin.close()
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def wait_for(description, probe, *children, timeout=75):
    print("Waiting for", description, flush=True)
    end = time.monotonic() + timeout
    last = None
    while time.monotonic() < end:
        for child in children:
            if child.poll() is not None:
                raise RuntimeError(f"{child.args[0]} exited with {child.returncode}")
        try:
            result = probe()
            if result:
                return result
        except (OSError, http.client.HTTPException) as error:
            last = error
        time.sleep(0.4)
    raise TimeoutError(f"Timed out waiting for {description}") from last


def ready(item):
    return any(c.get("type") == "Ready" and c.get("status") == "True"
               for c in item.get("status", {}).get("conditions", []))


def delete_after_partition(collection, obj, *children):
    """Resolve a lost DELETE response without ever deleting a replacement."""
    name, uid = obj["metadata"]["name"], obj["metadata"]["uid"]
    path = collection + "/" + name
    options = {"apiVersion": "v1", "kind": "DeleteOptions", "preconditions": {"uid": uid}}
    try:
        request(path, "DELETE", options)
    except (OSError, http.client.HTTPException) as error:
        print(f"Lost DELETE response for {path} ({error}), checking the original UID", flush=True)

        def check():
            for item in request(collection)["items"]:
                if item["metadata"]["name"] != name:
                    continue
                if item["metadata"]["uid"] != uid:
                    raise RuntimeError(f"Unexpected replacement at {path}")
                if not item["metadata"].get("deletionTimestamp"):
                    # The original may commit between this read and the retry.
                    request(path, "DELETE", options, expected=(200, 202, 404))
                return False
            return True

        wait_for(f"confirmed deletion of {path}", check, *children)


def firmware_node(chip):
    nodes = request("/api/v1/nodes")["items"]
    if len(nodes) > 2:
        raise RuntimeError("Unexpected node in the isolated emulator network")
    for node in nodes:
        annotations = node["metadata"]["annotations"]
        if annotations.get("kube32.io/firmware-chip") != chip or not ready(node):
            continue
        info = node["status"]["nodeInfo"]
        arch, slot = {"esp32c3": ("riscv32", 0), "esp32s3": ("xtensa", 0x340000)}[chip]
        if (info["operatingSystem"], info["architecture"]) != ("freertos", arch):
            raise RuntimeError(f"Unexpected {chip} node info: {info}")
        if annotations.get("kube32.io/firmware-slot-bytes") != str(slot):
            raise RuntimeError(f"Incorrect {chip} update slot capacity")
        if node["metadata"]["labels"].get("kube32.io/chip") != chip:
            raise RuntimeError(f"Missing {chip} placement label")
        if not annotations.get("kube32.io/free-peripherals", "").startswith("1/"):
            raise RuntimeError(f"Missing {chip} peripheral inventory")
        return node["metadata"]["name"]


def control_ready():
    if not request("/readyz", text=True, starting=True):
        return None
    node = firmware_node("esp32s3")
    if node:
        stats = request("/metrics", text=True)
        for sample in ("kube32_ready 1", "kube32_journal_enabled 1", "kube32_journal_write_errors_total 0"):
            if sample not in stats.splitlines():
                raise RuntimeError(f"Unexpected S3 health, missing {sample}")
        return node


def worker_link(monitor, up):
    """Switch the C3's emulated Ethernet link without pausing its CPU or timers."""
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(monitor))
        with sock.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("C3 monitor did not send a QMP greeting")
            for cmd in ({"execute": "qmp_capabilities"},
                        {"execute": "set_link", "arguments": {"name": "open_eth.0", "up": up}}):
                sock.sendall(json.dumps(cmd).encode() + b"\n")
                reply = json.loads(stream.readline())
                while "event" in reply:
                    reply = json.loads(stream.readline())
                if "return" not in reply:
                    raise RuntimeError(f"C3 monitor failed {cmd}: {reply}")


def check_image_placement(control, worker, cp, node):
    # Only the C3 carries the webhook module. Read its empty queue over
    # HTTP. No channels are subscribed and no events leave the emulator.
    name = "webhook"
    module = (Path("images") / (name + ".wasm")).read_bytes()
    image = "embedded/" + name + "@sha256:" + hashlib.sha256(module).hexdigest()

    def inventory(board):
        return {ref: item["sizeBytes"] for item in request("/api/v1/nodes/" + board)["status"]["images"]
                for ref in item["names"]}

    if image in inventory(cp) or inventory(node).get(image) != len(module):
        raise RuntimeError("Unexpected S3/C3 embedded image profiles")

    def both_schedulable():
        # The kubelet publishes Ready and the lifecycle controller removes
        # startup taints in separate writes. Check both boards in one list.
        nodes = request("/api/v1/nodes")["items"]
        return {n["metadata"]["name"] for n in nodes if ready(n)
                and not n.get("spec", {}).get("unschedulable")
                and not any(t.get("effect") in ("NoSchedule", "NoExecute")
                            for t in n.get("spec", {}).get("taints", []))} == {cp, node}

    wait_for("both boards to be schedulable before checking image digests", both_schedulable, control, worker)

    def create(pod, ref):
        return request(PODS, "POST", {"metadata": {"name": pod}, "spec": {
            "terminationGracePeriodSeconds": 1,
            "containers": [{"name": "demo", "image": ref, "resources": {"limits": {"memory": "8Ki"}},
                            "env": [{"name": "WEBHOOK_URL", "value": "http://127.0.0.1/unused"}]}]}}, expected=201)

    unavailable = create("unavailable", "embedded/echo@sha256:" + "0" * 64)
    if (unavailable["spec"].get("nodeName") or not any("2 node(s) lack embedded image echo" in c.get("message", "")
            for c in unavailable["status"]["conditions"])):
        raise RuntimeError(f"Unexpected digest placement: {unavailable}")
    request(PODS + "/unavailable", "DELETE")
    placed = create("worker-image", "wasm://" + image)
    if placed["spec"].get("nodeName") != node:
        raise RuntimeError(f"Expected the C3's embedded image: {placed}")
    wait_for("the digest-pinned C3 module to become Ready", lambda: ready(request(PODS + "/worker-image")), control, worker)
    image_id = request(PODS + "/worker-image")["status"]["containerStatuses"][0]["imageID"]
    if image_id != image.split("@")[1]:
        raise RuntimeError(f"Unexpected C3 module bytes: {image_id}")
    if not placed["spec"].get("overhead", {}).get("memory"):
        raise RuntimeError("The S3 did not account for a worker-only module")
    stats = request("/", pod="worker-image")
    if stats["queued"] or stats["delivered"] or stats["retrying"]:
        raise RuntimeError("Unexpected worker module")
    request(PODS + "/worker-image", "DELETE")
    wait_for("the C3 to release its module", lambda: not request(PODS)["items"], control, worker)
    print("S3 selected a worker-only module by digest and refused a mismatched build", flush=True)


def check_cpu_capacity(control, worker, node):
    if request("/api/v1/nodes/" + node)["status"]["allocatable"]["cpu"] != "1":
        raise RuntimeError("Expected a single-core C3")
    containers = [{"name": "echo", "image": "embedded/echo",
                   "resources": {"requests": {"cpu": "1001m"}, "limits": {"memory": "16Ki"}}}]
    blocked = request(PODS, "POST", {"metadata": {"name": "over"},
                                    "spec": {"nodeSelector": {"kubernetes.io/hostname": node},
                                             "containers": containers}}, expected=201)
    if blocked["spec"].get("nodeName") or not any("Insufficient cpu" in c.get("message", "")
                                                  for c in blocked["status"]["conditions"]):
        raise RuntimeError(f"The S3 should refuse a 1001m request on one core: {blocked}")
    request(PODS + "/over", "DELETE")
    request(PODS, "POST", {"metadata": {"name": "pinned"},
                           "spec": {"nodeName": node, "containers": containers}}, expected=201)
    wait_for("C3 admission to reject the pre-bound 1001m Pod",
             lambda: request(PODS + "/pinned").get("status", {}).get("reason") == "OutOfcpu", control, worker)
    request(PODS + "/pinned", "DELETE")
    wait_for("the rejected Pod to retire", lambda: not request(PODS)["items"], control, worker)
    print("S3 placement and C3 admission enforced single-core CPU capacity", flush=True)


def check_replica_set(control, worker, cp, node):
    # The C3 already serves a client. Adopt it, add a second replica on
    # the S3, then scale down and orphan the C3 without resetting its Wasm.
    path = REPLICA_SETS + "/edge"
    labels = {"app": "edge"}

    def spec(board):
        return {"nodeSelector": {"kubernetes.io/hostname": board}, "terminationGracePeriodSeconds": 0,
                "containers": [{"name": "echo", "image": "embedded/echo", "resources": {"limits": {"memory": "8Ki"}}}]}

    kept = request(PODS, "POST", {"metadata": {"name": "kept", "labels": labels,
                    "annotations": {"controller.kubernetes.io/pod-deletion-cost": "100"}}, "spec": spec(node)}, expected=201)
    wait_for("the C3 to serve the original Pod", lambda: ready(request(PODS + "/kept")), control, worker)
    if request("/before", pod="kept").get("requests") != 1:
        raise RuntimeError("Unexpected starting counter on the C3")
    manifest = {"apiVersion": "apps/v1", "kind": "ReplicaSet", "metadata": {"name": "edge"}, "spec": {
        "replicas": 2, "selector": {"matchLabels": labels},
        "template": {"metadata": {"labels": dict(labels, track="v2")}, "spec": spec(cp)}}}
    apply_path = path + "?fieldManager=fleet"
    owner = request(apply_path, "PATCH", manifest, apply=True, expected=201)

    def serving():
        status = request(path).get("status", {})
        return status.get("readyReplicas") == 2 and status.get("fullyLabeledReplicas") == 1

    wait_for("one adopted C3 Pod and one new S3 Pod", serving, control, worker)
    request(path + "/scale?fieldManager=site", "PATCH", {"spec": {"replicas": 1}})
    wait_for("ReplicaSet scale-down", lambda: len(request(PODS)["items"]) == 1, control, worker)
    conflict = request(apply_path, "PATCH", manifest, apply=True, expected=409)
    if "site" not in conflict["message"] or conflict["details"]["causes"][0]["field"] != ".spec.replicas":
        raise RuntimeError(f"Missing ReplicaSet scale conflict: {conflict}")
    del manifest["spec"]["replicas"]
    reapplied = request(apply_path, "PATCH", manifest, apply=True, expected=200)
    if reapplied["metadata"]["uid"] != owner["metadata"]["uid"] or reapplied["spec"]["replicas"] != 1:
        raise RuntimeError("Reapplying the ReplicaSet changed the site's replica count or identity")
    print("S3 preserved the site's replica count when the fleet reapplied its template", flush=True)
    meta = request(PODS + "/kept")["metadata"]
    if meta["uid"] != kept["metadata"]["uid"] or meta["ownerReferences"][0]["uid"] != owner["metadata"]["uid"]:
        raise RuntimeError(f"Lost the adopted C3 Pod during scale-down: {meta}")
    request(path, "DELETE", {"propagationPolicy": "Orphan"}, expected=202)
    wait_for("the S3 to finish orphaning the Pod", lambda: not request(REPLICA_SETS)["items"], control, worker)
    meta = request(PODS + "/kept")["metadata"]
    if meta.get("ownerReferences") or meta["uid"] != kept["metadata"]["uid"] or request("/after", pod="kept").get("requests") != 2:
        raise RuntimeError(f"The original Pod did not keep serving after orphan deletion: {meta}")
    manifest["spec"]["replicas"] = 1
    owner = request(REPLICA_SETS, "POST", manifest, expected=201)
    wait_for("the replacement ReplicaSet to adopt the C3 Pod",
             lambda: any(r["uid"] == owner["metadata"]["uid"] for r in
                         request(PODS + "/kept")["metadata"].get("ownerReferences", [])), control, worker)
    request(path, "DELETE", {"propagationPolicy": "Foreground"}, expected=202)
    wait_for("the S3 to finish foreground deletion", lambda: not request(REPLICA_SETS)["items"], control, worker)
    if request(PODS)["items"]:
        raise RuntimeError("The ReplicaSet disappeared before the C3 acknowledged deletion")
    print("S3 adopted a running C3 Pod, scaled, orphaned and re-adopted it before foreground deletion", flush=True)


def check_driver_history(control, worker, node):
    sets = "/apis/apps/v1/namespaces/default/daemonsets"
    records = "/apis/apps/v1/namespaces/default/controllerrevisions"
    path = sets + "/driver"
    labels = {"app": "driver"}
    image = "embedded/echo:v1"
    created = request(sets, "POST", {
        "apiVersion": "apps/v1", "kind": "DaemonSet", "metadata": {"name": "driver"},
        "spec": {"revisionHistoryLimit": 1, "selector": {"matchLabels": labels},
                 "template": {"metadata": {"labels": labels}, "spec": {
                     "nodeSelector": {"kubernetes.io/arch": "riscv32"}, "terminationGracePeriodSeconds": 1,
                     "containers": [{"name": "sensor", "image": image, "resources": {"limits": {"memory": "32Ki"}}}]}}},
    }, expected=201)

    def active(tag):
        doc = request(path)
        status = doc.get("status", {})
        if (status.get("observedGeneration") != doc["metadata"]["generation"] or
                status.get("numberAvailable") != 1 or status.get("updatedNumberScheduled") != 1):
            return None
        group = request(PODS + "?labelSelector=app%3Ddriver")["items"]
        if len(group) != 1:
            return None
        pod = group[0]
        if ready(pod) and pod["spec"]["nodeName"] == node and pod["spec"]["containers"][0]["image"] == tag:
            return pod

    def history():
        return {r["revision"]: r for r in request(records + "?labelSelector=app%3Ddriver")["items"]}

    first = wait_for("one DaemonSet Pod on the C3", lambda: active(image), control, worker)
    original = history()[1]
    if original["metadata"]["ownerReferences"][0]["uid"] != created["metadata"]["uid"]:
        raise RuntimeError("The S3 recorded a revision for the wrong DaemonSet")
    next_tag = "embedded/echo:v2"
    request(path, "PATCH", {"spec": {"template": {"metadata": {"labels": {"updated": "yes"}},
            "spec": {"containers": [{"name": "sensor", "image": next_tag}]}}}}, strategic=True)
    wait_for("the C3 to serve the second driver", lambda: active(next_tag), control, worker)
    request(path, "PATCH", original["data"], strategic=True)
    restored = wait_for("the C3 to serve the restored driver", lambda: active(image), control, worker)
    records_by_id = history()
    if (set(records_by_id) != {2, 3} or records_by_id[3]["metadata"]["uid"] != original["metadata"]["uid"] or
            first["metadata"]["uid"] == restored["metadata"]["uid"] or "updated" in restored["metadata"]["labels"] or
            request("/driver", pod=restored["metadata"]["name"]).get("requests") != 1):
        raise RuntimeError("Unexpected DaemonSet revision or Pod state after rollback")
    request(path, "DELETE")
    wait_for("the S3 to clean up driver Pods and revisions",
             lambda: not history() and not request(PODS)["items"], control, worker)
    print("S3 rolled back a DaemonSet driver and C3 served the restored Pod", flush=True)


def check_stateful_identity(control, worker, node, monitor):
    sets = "/apis/apps/v1/namespaces/default/statefulsets"
    path = sets + "/peer"
    name = "peer-4"
    pod_path = PODS + "/" + name
    labels = {"app": "peer"}
    services = "/api/v1/namespaces/default/services"
    request(services, "POST", {"metadata": {"name": "peers"}, "spec": {"clusterIP": "None", "selector": labels,
            "ports": [{"name": "http", "port": 80, "targetPort": 8080}]}}, expected=201)

    def addresses():
        endpoints = request("/api/v1/namespaces/default/endpoints/peers")
        return [(a.get("hostname"), a["targetRef"].get("uid"))
                for subset in endpoints.get("subsets", []) for a in subset.get("addresses", [])]

    request(sets, "POST", {
        "apiVersion": "apps/v1", "kind": "StatefulSet", "metadata": {"name": "peer"},
        "spec": {"serviceName": "peers", "ordinals": {"start": 4}, "selector": {"matchLabels": labels},
                 "template": {"metadata": {"labels": labels}, "spec": {
                     "nodeSelector": {"kubernetes.io/arch": "riscv32"}, "terminationGracePeriodSeconds": 0,
                     "tolerations": [{"key": "node.kubernetes.io/unreachable", "operator": "Exists",
                                      "effect": "NoExecute", "tolerationSeconds": 0}],
                     "containers": [{"name": "peer", "image": "embedded/echo", "resources": {"limits": {"memory": "32Ki"}}}]}}},
    }, expected=201)

    def serving(previous=None):
        status = request(path).get("status", {})
        pod = request(pod_path, starting=True)
        if not pod or not ready(pod) or status.get("availableReplicas") != 1:
            return None
        meta, spec = pod["metadata"], pod["spec"]
        if meta["uid"] == previous or meta.get("deletionGracePeriodSeconds") is not None:
            return None
        if (spec["nodeName"] != node or spec["hostname"] != name or spec["subdomain"] != "peers" or
                meta["labels"]["apps.kubernetes.io/pod-index"] != "4" or
                meta["labels"]["controller-revision-hash"] != status["updateRevision"]):
            raise RuntimeError("The C3 Pod lost its stable identity")
        if addresses() != [(name, meta["uid"])]:
            raise RuntimeError("Headless Service did not publish the correct Pod identity")
        return meta["uid"]

    uid = wait_for("a stable StatefulSet ordinal on the C3", serving, control, worker)
    if request("/before", pod=name).get("requests") != 1:
        raise RuntimeError("Unexpected initial Pod state")

    def held():
        board = request("/api/v1/nodes/" + node)
        pod = request(pod_path)
        if pod["metadata"]["uid"] != uid or pod["spec"].get("nodeName") != node:
            raise RuntimeError("The S3 released an ordinal before its board acknowledged termination")
        return (any(t["effect"] == "NoExecute" for t in board.get("spec", {}).get("taints", [])) and
                not ready(pod) and request(path)["status"]["readyReplicas"] == 0)

    worker_link(monitor, False)
    try:
        wait_for("the S3 to reserve the ordinal beyond zero toleration", held, control, worker, timeout=135)
        if addresses():
            raise RuntimeError("Headless Service kept routing to a disconnected Pod")
        request(pod_path, "DELETE")
        stopping = request(pod_path)
        if stopping["metadata"].get("deletionGracePeriodSeconds") != 0 or not held():
            raise RuntimeError("A zero-grace Pod spec bypassed the offline board")
    finally:
        worker_link(monitor, True)
    wait_for("a new Pod UID at the same ordinal", lambda: serving(uid), control, worker, timeout=120)
    if request("/after", pod=name).get("requests") != 1:
        raise RuntimeError("The old Wasm instance is still serving the ordinal")
    request(path, "DELETE")
    wait_for("the C3 to release its StatefulSet Pod", lambda: not request(PODS)["items"], control, worker)
    request(services + "/peers", "DELETE")
    print("S3 reserved the disconnected C3 ordinal until stop acknowledgement", flush=True)


def exercise(control, worker, cp, monitor, partitions):
    node = wait_for("the FreeRTOS/riscv32 worker to register Ready", lambda: firmware_node("esp32c3"), control, worker)
    print("Registered", node, flush=True)
    if any(s["medium"] == "flash" for s in request("/blobs", port=POD_PORT)["stores"]):
        raise RuntimeError("The C3 exposed its running partition as blob storage")
    worker_path = "/api/v1/nodes/" + node
    check_image_placement(control, worker, cp, node)
    check_cpu_capacity(control, worker, node)
    check_replica_set(control, worker, cp, node)
    # Select the S3's current firmware. The single-slot C3 must stay
    # outside the rollout, even when both chips are Ready together.
    rollouts = "/apis/kube32.io/v1/firmwarerollouts"
    board = request("/api/v1/nodes/" + cp)["metadata"]
    sha = board["annotations"]["kube32.io/firmware-sha256"]
    request(rollouts, "POST", {
        "apiVersion": "kube32.io/v1", "kind": "FirmwareRollout", "metadata": {"name": "canary"},
        "spec": {"sha256": sha, "nodeSelector": {"kube32.io/chip": "esp32s3"}, "paused": True},
    })

    def selected(phase):
        status = request(rollouts + "/canary").get("status", {})
        if status.get("phase") == "Failed":
            raise RuntimeError(f"S3 selection failed: {status}")
        if status.get("phase") != phase:
            return False
        return status["totalNodes"] == status["updatedNodes"] == 1 and status["targets"] == {cp: board["uid"]}

    wait_for("only the S3 to be selected for firmware", lambda: selected("Paused"), control, worker)
    request(rollouts + "/canary", "PATCH", {"spec": {"paused": False}})
    wait_for("confirmation of the existing S3 image", lambda: selected("Complete"), control, worker)
    if "kube32.io/firmware" in request(worker_path)["metadata"]["annotations"]:
        raise RuntimeError("The rollout targeted the C3")
    request(rollouts + "/canary", "DELETE")
    taint = {"key": "example.com/reserved", "value": "probe", "effect": "NoSchedule"}
    request(worker_path, "PATCH", {"spec": {"taints": [taint]}})
    term = {"matchExpressions": [{"key": "kubernetes.io/arch", "operator": "In", "values": ["riscv32"]}]}
    resources = {"memory": "32Ki"}
    template = {
        "metadata": {"labels": {"app": "probe"}},
        "spec": {
            "affinity": {"nodeAffinity": {"requiredDuringSchedulingIgnoredDuringExecution": {"nodeSelectorTerms": [term]}}},
            "terminationGracePeriodSeconds": 1,
            "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                            "ports": [{"name": "http", "containerPort": 8080}],
                            "startupProbe": {"httpGet": {"port": "http", "path": "/healthz"}, "periodSeconds": 1},
                            "readinessProbe": {"httpGet": {"port": 8080, "path": "/healthz"},
                                               "periodSeconds": 1, "successThreshold": 2},
                            "resources": {"requests": resources, "limits": resources}}],
        },
    }
    request(DEPLOYMENTS, "POST", {
        "apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "probe"},
        "spec": {"replicas": 1, "selector": {"matchLabels": {"app": "probe"}},
                 "strategy": {"type": "Recreate"}, "template": template},
    })

    def pending():
        pods = request(PODS)["items"]
        if not pods:
            return None
        if len(pods) != 1 or pods[0]["spec"].get("nodeName"):
            raise RuntimeError("The scheduler bypassed the required architecture or the C3 reservation")
        return any(c.get("reason") == "Unschedulable" and "untolerated taint" in c.get("message", "")
                   for c in pods[0]["status"].get("conditions", []))

    wait_for("Pending while the only RISC-V board is reserved", pending, control, worker)
    request(worker_path, "PATCH", {"spec": {"taints": None}})

    def running():
        pods = request(PODS)["items"]
        if len(pods) > 1:
            raise RuntimeError("Recreate started a second pod before releasing the first")
        if not pods:
            return None
        pod = pods[0]
        if pod["status"]["phase"] == "Failed":
            raise RuntimeError(f"Firmware pod failed: {pod['status']}")
        if pod["metadata"]["name"] != previous and pod["spec"].get("nodeName") == node and ready(pod):
            state = pod["status"]["containerStatuses"][0]
            if not state.get("started") or not state.get("ready") or state.get("restartCount"):
                raise RuntimeError(f"C3 probe state disagrees with Pod readiness: {state}")
            return pod["metadata"]["name"]

    previous = None
    for revision in (1, 2):
        if previous:
            request(worker_path, "PATCH", {"spec": {"taints": [taint]}})
            request(DEPLOYMENTS + "/probe", "PATCH", {
                "spec": {"template": {"metadata": {"labels": {"revision": str(revision)}},
                                      "spec": {"tolerations": [dict(taint, operator="Equal")]}}},
            })
        name = wait_for(f"pod revision {revision} to become Ready", running, control, worker)
        for count in (1, 2):
            path = f"/probe/{revision}/{count}"
            echo = request(path, pod=name)
            if echo.get("pod") != "echo" or echo.get("requests") != count or path not in echo.get("request", ""):
                raise RuntimeError(f"Bad echo from {name}: {echo}")
            print(name, "served", path, flush=True)
        previous = name

    # A server-side drain preview must leave the Pod and its state alone.
    path = f"{PODS}/{previous}"
    uid = request(path)["metadata"]["uid"]
    request(path + "/eviction", "POST", {
        "kind": "Eviction", "apiVersion": "policy/v1", "metadata": {"name": previous},
        "deleteOptions": {"gracePeriodSeconds": 0, "dryRun": ["All"], "preconditions": {"uid": uid}},
    })
    if request("/apis/kube32.io/v1/namespaces/default/checkpoints")["items"] or request(path)["metadata"]["uid"] != uid:
        raise RuntimeError("The drain preview changed the workload")

    # A NoSchedule toleration cannot keep a Pod on a NoExecute node.
    request(worker_path, "PATCH", {"spec": {"taints": [dict(taint, effect="NoExecute")]}})

    def replaced():
        pods = request(PODS)["items"]
        if not pods or any(p["metadata"]["name"] == previous for p in pods):
            return False
        return pending()

    wait_for("NoExecute eviction and a Pending replacement", replaced, control, worker)

    # Roll back from the archived ReplicaSet with the JSON Patch sent
    # by kubectl. The old set must recover its identity and run on C3.
    def revisions():
        sets = request(REPLICA_SETS + "?labelSelector=app%3Dprobe")["items"]
        return {int(rs["metadata"]["annotations"]["deployment.kubernetes.io/revision"]): rs for rs in sets}

    versions = revisions()
    if set(versions) != {1, 2}:
        raise RuntimeError("S3 did not keep both probe revisions")
    original = versions[1]
    restore = original["spec"]["template"]
    del restore["metadata"]["labels"]["pod-template-hash"]
    previous = request(PODS)["items"][0]["metadata"]["name"]
    request(DEPLOYMENTS + "/probe", "PATCH", [{"op": "replace", "path": "/spec/template", "value": restore}])
    wait_for("the S3 to restore the first ReplicaSet", lambda: 3 in revisions(), control, worker)
    request(worker_path, "PATCH", {"spec": {"taints": None}})
    restored = wait_for("the C3 to serve the restored build", running, control, worker)
    owner = request(f"{PODS}/{restored}")["metadata"]["ownerReferences"][0]
    if (owner["kind"] != "ReplicaSet" or owner["uid"] != original["metadata"]["uid"] or
            revisions()[3]["metadata"]["uid"] != owner["uid"] or request("/restored", pod=restored).get("requests") != 1):
        raise RuntimeError("C3 did not run the original revision")
    print("S3 rolled back to a retained ReplicaSet and C3 served the restored Pod", flush=True)
    request(DEPLOYMENTS + "/probe", "DELETE")
    wait_for("the worker to release the last pod", lambda: not request(PODS)["items"], control, worker)
    wait_for("probe revision cleanup", lambda: not revisions(), control, worker)

    # The S3 has room for both replicas. Require independent hosts, then
    # make the scheduler re-evaluate the pending replica on the C3.
    request(worker_path, "PATCH", {"spec": {"taints": [taint]}})
    labels = {"app": "distributed"}
    template["metadata"]["labels"] = labels
    del template["spec"]["affinity"]
    # Default a missing memory request from a numeric limit. Reserving
    # the default 64 KiB plus overhead can strand a small C3.
    template["spec"]["containers"][0]["resources"] = {"requests": {}, "limits": {"memory": 32768}}
    template["spec"]["topologySpreadConstraints"] = [
        {"maxSkew": 1, "minDomains": 2, "topologyKey": "kubernetes.io/hostname",
         "nodeTaintsPolicy": "Honor", "whenUnsatisfiable": "DoNotSchedule",
         "labelSelector": {"matchLabels": labels}}
    ]
    deployment = request(DEPLOYMENTS, "POST", {
        "apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "distributed"},
        "spec": {"replicas": 1, "selector": {"matchLabels": labels}, "template": template},
    })
    # A real usage reading on the S3 must drive the second replica. Keep
    # the worker reserved until the scheduler explains the unsatisfied spread.
    autoscalers = "/apis/autoscaling/v2/namespaces/default/horizontalpodautoscalers"
    request(autoscalers, "POST", {
        "apiVersion": "autoscaling/v2", "kind": "HorizontalPodAutoscaler", "metadata": {"name": "distributed"},
        "spec": {"scaleTargetRef": {"apiVersion": "apps/v1", "kind": "Deployment", "name": "distributed"},
                 "minReplicas": 1, "maxReplicas": 2,
                 "metrics": [{"type": "Resource", "resource": {"name": "memory",
                              "target": {"type": "AverageValue", "averageValue": "1Ki"}}}]},
    })

    def waiting_for_host():
        pods = request(PODS)["items"]
        if len(pods) != 2:
            return False
        bound = [p for p in pods if p["spec"].get("nodeName")]
        if len(bound) > 1:
            raise RuntimeError(f"Both replicas were bound while the C3 was reserved: {[p['spec']['nodeName'] for p in bound]}")
        return (len(bound) == 1 and bound[0]["spec"]["nodeName"] == cp and ready(bound[0])
                and any("topology spread" in c.get("message", "") for p in pods
                        for c in p["status"].get("conditions", [])))

    wait_for("one S3 replica and a second replica waiting for a host", waiting_for_host, control, worker)
    scale = request(autoscalers + "/distributed/status")["status"]
    if (scale["desiredReplicas"] != 2 or not scale["currentMetrics"]
            or not scale["currentMetrics"][0]["resource"]["current"]["averageValue"]):
        raise RuntimeError(f"Expected a memory-driven scale on the S3: {scale}")
    request(autoscalers + "/distributed", "DELETE")
    print("S3 scaled from one to two replicas using live Wasm memory usage", flush=True)
    request(worker_path, "PATCH", {"spec": {"taints": None}})

    def distributed():
        pods = request(PODS)["items"]
        return (len(pods) == 2 and all(ready(p) for p in pods)
                and {p["spec"].get("nodeName") for p in pods} == {cp, node})

    wait_for("two Ready replicas on separate boards", distributed, control, worker)
    protection = request(BUDGETS, "POST", {
        "apiVersion": "policy/v1", "kind": "PodDisruptionBudget", "metadata": {"name": "distributed"},
        "spec": {"minAvailable": "100%", "selector": {"matchLabels": labels}},
    })
    target = next(p for p in request(PODS)["items"] if p["spec"]["nodeName"] == node)
    path = PODS + "/" + target["metadata"]["name"] + "/eviction"
    eviction = {"kind": "Eviction", "apiVersion": "policy/v1", "deleteOptions": {"gracePeriodSeconds": 0}}
    blocked = request(path, "POST", eviction, expected=429)
    if blocked.get("reason") != "TooManyRequests" or "distributed" not in blocked.get("message", ""):
        raise RuntimeError(f"Missing budget diagnostic: {blocked}")
    budget = BUDGETS + "/distributed"

    def allowance(expected):
        status = request(budget + "/status").get("status", {})
        return (status.get("disruptionsAllowed") == expected and status.get("currentHealthy") == 2
                and status.get("expectedPods") == 2 and status.get("desiredHealthy") == 2 - expected)

    wait_for("the S3 to protect both replicas during a drain", lambda: allowance(0), control, worker)
    request(budget, "PATCH", {"spec": {"minAvailable": None, "maxUnavailable": "50%"}})
    wait_for("a disruption budget allowing one eviction", lambda: allowance(1), control, worker)
    request(path + "?dryRun=All", "POST", eviction, expected=201)
    if not distributed() or not allowance(1):
        raise RuntimeError("A drain preview consumed the budget")

    # Cut the C3 link long enough to miss its Lease, but well within the
    # Pod's 300 s toleration. No delete, termination or reboot is involved.
    uid = target["metadata"]["uid"]
    workload = PODS + "/" + target["metadata"]["name"]

    def partitioned():
        pod = request(workload)
        if pod["metadata"]["uid"] != uid or pod["spec"].get("nodeName") != node:
            raise RuntimeError("Lost the original binding during the toleration")
        status = request(budget + "/status").get("status", {})
        return (status.get("currentHealthy") == 1 and status.get("disruptionsAllowed") == 0 and
                any(c.get("type") == "Ready" and c.get("status") == "False" and c.get("reason") == "NodeNotReady"
                    for c in pod.get("status", {}).get("conditions", [])))

    name = target["metadata"]["name"]
    if request("/before-link-loss", pod=name).get("requests") != 1:
        raise RuntimeError("Expected a fresh echo instance on the C3")
    # Multiple link transitions exercise different receive-ring positions.
    for cycle in range(partitions):
        worker_link(monitor, False)
        try:
            wait_for("C3 lease expiry to withdraw one ready replica", partitioned, control, worker, timeout=125)
            other = next(p for p in request(PODS)["items"] if p["spec"]["nodeName"] == cp)
            request(PODS + "/" + other["metadata"]["name"] + "/eviction", "POST", eviction, expected=429)
        finally:
            worker_link(monitor, True)
        wait_for("C3 reconnect and fresh Pod readiness", lambda: distributed() and allowance(1) and firmware_node("esp32c3"),
                 control, worker, timeout=120)
        if request(workload)["metadata"]["uid"] != uid or request("/after-link-loss", pod=name).get("requests") != cycle + 2:
            raise RuntimeError("A brief partition replaced the C3 Pod or lost its state")
        print(name, "retained its binding and echo counter after reconnect", cycle + 1, flush=True)
    delete_after_partition(BUDGETS, protection, control, worker)
    delete_after_partition(DEPLOYMENTS, deployment, control, worker)
    wait_for("both replicas to terminate", lambda: not request(PODS)["items"], control, worker)

    # A PSRAM limit remains a placement requirement when another key
    # appears in requests. The C3 advertises no external RAM.
    limited = request(PODS, "POST", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "limited"},
        "spec": {"nodeSelector": {"kubernetes.io/arch": "riscv32"},
                 "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                 "resources": {"requests": {"memory": "8Ki"},
                                               "limits": {"esp.io/psram": 8192}}}]},
    })
    if limited["spec"].get("nodeName") or not any(
        "Insufficient esp32.io/psram" in c.get("message", "") for c in limited["status"]["conditions"]
    ):
        raise RuntimeError(f"PSRAM requirement was lost on the C3: {limited['status']}")
    request(PODS + "/limited", "DELETE")

    # GPIO 0 is an output on the C3. The S3 reserves it for input.
    # Echo holds a grant without doing any electrical I/O in the emulator.
    def reserve_pin(name):
        return request(PODS, "POST", {
            "apiVersion": "v1", "kind": "Pod", "metadata": {"name": name},
            "spec": {"terminationGracePeriodSeconds": 1,
                     "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                     "resources": {"requests": {"esp32.io/gpio-0": 1, "memory": "16Ki"}}}]},
        })

    first = reserve_pin("pin-owner")
    if first["spec"].get("nodeName") != node:
        raise RuntimeError(f"GPIO 0 must bind to the C3: {first['status']}")
    pending_pin = reserve_pin("pin-next")
    if pending_pin["spec"].get("nodeName") or not any(
        "2 Insufficient esp32.io/gpio-0" in c.get("message", "") for c in pending_pin["status"]["conditions"]
    ):
        raise RuntimeError(f"Expected both boards to reject a second GPIO 0 claim: {pending_pin['status']}")

    def holding_pin():
        inventory = request(worker_path)["metadata"]["annotations"]["kube32.io/free-peripherals"]
        return not int(inventory.split("/")[1], 16) & 1 and ready(request(PODS + "/pin-owner"))

    wait_for("C3 heartbeat to reflect GPIO 0 ownership", holding_pin, control, worker)
    # With the worker disconnected it cannot have stopped its task. Even
    # a control plane still waiting for UTC must retain the old binding.
    owner = PODS + "/pin-owner"
    hold = ["sampling.example.org/archive"]
    request(owner, "PATCH", {"metadata": {"finalizers": hold}})
    worker_link(monitor, False)
    try:
        request(owner, "DELETE", expected=202)
        stopping = request(owner)
        meta = stopping["metadata"]
        if (meta["uid"] != first["metadata"]["uid"] or stopping["spec"].get("nodeName") != node
                or meta.get("deletionGracePeriodSeconds") != 1):
            raise RuntimeError(f"Lost the terminating C3 owner: {meta}")
        request(owner, "DELETE", expected=202)
        if request(PODS + "/pin-next")["spec"].get("nodeName"):
            raise RuntimeError("Reassigned GPIO 0 before the C3 stopped the original task")
        if not meta.get("deletionTimestamp"):
            print("S3 retained a terminating C3 binding without UTC", flush=True)
    finally:
        worker_link(monitor, True)

    def transferred():
        current = request(PODS + "/pin-next")
        return (current["metadata"]["uid"] == pending_pin["metadata"]["uid"]
                and current["spec"].get("nodeName") == node and ready(current))

    wait_for("pending GPIO 0 owner to acquire the C3 pin", transferred, control, worker)
    old = request(owner)
    if (old["status"].get("reason") != "Terminated" or old["status"].get("phase") != "Failed"
            or old["metadata"].get("finalizers") != hold):
        raise RuntimeError(f"The C3 did not acknowledge termination under a finalizer: {old}")
    request(owner, "PATCH", {"metadata": {"uid": first["metadata"]["uid"], "finalizers": []}})
    request(owner, expected=404)
    print("C3 stopped the old task and reassigned GPIO 0 before external cleanup finished", flush=True)
    request(PODS + "/pin-next", "DELETE")
    wait_for("the C3 to release its pin owner", lambda: not request(PODS)["items"], control, worker)
    check_driver_history(control, worker, node)
    check_stateful_identity(control, worker, node, monitor)


def serve_local(control, node):
    # Exercise all three API resources and the actual port 80 Ingress path.
    request("/api/v1/namespaces/default/services", "POST", {
        "apiVersion": "v1", "kind": "Service", "metadata": {"name": "echo"},
        "spec": {"selector": {"app": "echo"}, "ports": [{"name": "http", "port": 80, "targetPort": 7000}]},
    })
    backend = {"service": {"name": "echo", "port": {"number": 80}}}
    request("/apis/networking.k8s.io/v1/namespaces/default/ingresses", "POST", {
        "apiVersion": "networking.k8s.io/v1", "kind": "Ingress", "metadata": {"name": "echo"},
        "spec": {"rules": [{"http": {"paths": [{"path": "/echo", "pathType": "Prefix", "backend": backend}]}}]},
    })
    # The peer must start on the board that hosts echo. Its own hard
    # anti-affinity excludes a later Pod even when that Pod has no rules.
    required = "requiredDuringSchedulingIgnoredDuringExecution"
    host = "kubernetes.io/hostname"

    def together(app):
        return {required: [{"topologyKey": host, "labelSelector": {"matchLabels": {"app": app}}}]}

    small = [{"name": "echo", "image": "wasm://embedded/echo:v1", "resources": {"limits": {"memory": "16Ki"}}}]
    peer = request(PODS, "POST", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "peer"},
        "spec": {"containers": small, "terminationGracePeriodSeconds": 0,
                 "affinity": {"podAffinity": together("echo"), "podAntiAffinity": together("separate")}},
    })
    if peer["spec"].get("nodeName") or "pod affinity" not in str(peer["status"]["conditions"]):
        raise RuntimeError("Peer scheduled before its dependency existed")

    resources = {"memory": "64Ki", "esp32.io/psram": "64Ki"}
    pod = request(PODS, "POST", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "local", "labels": {"app": "echo"}},
        "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                 "ports": [{"name": "http", "containerPort": 7000}],
                                 "resources": {"requests": resources, "limits": resources}}]},
    })
    if pod["spec"].get("nodeName") != node:
        raise RuntimeError("Pod requesting PSRAM was not assigned to the S3")
    wait_for("the S3 pod to become Ready", lambda: ready(request(PODS + "/local")), control)

    def companion():
        current = request(PODS + "/peer")
        if current["metadata"]["uid"] != peer["metadata"]["uid"] or current["spec"].get("nodeName") not in (None, "", node):
            raise RuntimeError("The waiting peer was replaced or placed on another board")
        return ready(current)

    wait_for("the original peer to join echo on the S3", companion, control)
    blocked = request(PODS, "POST", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "separate", "labels": {"app": "separate"}},
        "spec": {"containers": small, "nodeSelector": {host: node}},
    })
    if blocked["spec"].get("nodeName") or "existing pods' anti-affinity" not in str(blocked["status"]["conditions"]):
        raise RuntimeError(f"The scheduler ignored the peer's exclusion: {blocked['status']}")
    request(PODS + "/separate", "DELETE")
    request(PODS + "/peer", "DELETE")
    wait_for("the S3 to release the companion", lambda: len(request(PODS)["items"]) == 1, control)
    ingress(control, "/echo/before")
    return pod["metadata"]["uid"]


def ingress(control, path):
    reply = wait_for("Ingress to serve " + path, lambda: request(path, port=INGRESS_PORT, starting=True), control)
    if reply.get("pod") != "echo" or path not in reply.get("request", ""):
        raise RuntimeError(f"Bad Ingress response: {reply}")


def emulator(chip, flash, work, qemu):
    target = "xtensa" if chip == "esp32s3" else "riscv32"
    if not qemu:
        binary = "qemu-system-" + target
        tools = Path(os.environ.get("IDF_TOOLS_PATH", "~/.espressif")).expanduser()
        matches = sorted(tools.glob(f"tools/qemu-{target}/*/qemu/bin/{binary}"))
        qemu = shutil.which(binary) or (str(matches[-1]) if matches else None)
        if not qemu:
            raise RuntimeError(f"Install Espressif {binary}")

    shutil.copyfile(flash, work / (chip + ".bin"))
    cmd = [qemu, "-M", chip, "-nographic", "-monitor", "none", "-no-reboot",
           "-drive", f"file={chip}.bin,if=mtd,format=raw"]
    if chip == "esp32s3":
        # QEMU's virtual eFuses start blank. Set a distinct local MAC
        # (BLK1) and BLK_VERSION_MAJOR=1 (BLK2 bit 128). This selects IDF's
        # factory calibration path. The emulator has no analog ADC to poll.
        efuses = bytearray(1024)
        efuses[0x18:0x1e] = bytes.fromhex("030000000002")
        efuses[0x40] = 1
        (work / "efuses.bin").write_bytes(efuses)
        cmd += ["-m", "2M", "-drive", "file=efuses.bin,if=none,format=raw,id=efuse",
                "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse"]
        nic = f"hostfwd=tcp:127.0.0.1:{API_PORT}-:6443,hostfwd=tcp:127.0.0.1:{INGRESS_PORT}-:80"
    else:
        # The C3's default AP gateway maps to the S3's forwarded API port.
        cmd += ["-qmp", "unix:network.qmp,server=on,wait=off"]
        nic = f"net=192.168.4.0/24,host=192.168.4.1,hostfwd=tcp:127.0.0.1:{POD_PORT}-:7000"
    return cmd + ["-nic", "user,model=open_eth," + nic]


def console_command(child, serial, command, marker):
    return uart_response(child, serial, ("K32_CMD:" + command + "\n").encode(), marker)


def uart_response(child, serial, data, marker):
    offset = serial.stat().st_size
    child.stdin.write(data)
    child.stdin.flush()
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        reply = serial.read_bytes()[offset:].decode(errors="replace")
        if marker in reply:
            return reply
        if "K32_ERR" in reply or child.poll() is not None:
            raise RuntimeError(f"UART command failed while waiting for {marker}")
        time.sleep(0.1)
    raise TimeoutError(f"UART did not return {marker}")


def check_serial_api(worker, uart, token, node):
    request = (f"GET /api/v1/nodes/{node} HTTP/1.1\r\nHost: kube32-apiserver\r\n"
               f"Authorization: Bearer {token}\r\nConnection: close\r\n\r\n").encode()
    header = f"K32_OPEN 9 6443 {len(request)} {zlib.crc32(request):08x}\n".encode()
    stream = uart_response(worker, uart, header + request, "K32_END 9 0").encode()
    output = bytearray()
    for frame in re.finditer(rb"\x1eK32_DATA 9 (\d+) ([0-9a-f]+)\n", stream):
        size = int(frame[1])
        data = stream[frame.end():frame.end() + size]
        if len(data) != size or zlib.crc32(data) != int(frame[2], 16):
            raise RuntimeError("Corrupt API response over serial")
        output.extend(data)
    if not output.startswith(b"HTTP/1.1 200 ") or node.encode() not in output:
        raise RuntimeError("Worker failed to forward a serial API request to the control plane")
    print("C3 serial gateway read the authenticated Node over HTTPS", flush=True)


def enable_credentials(child, serial):
    # The firmware reboots after committing the administrator token.
    # With -no-reboot this exits the emulator, preserving its flash.
    admin = secrets.token_hex(24)
    console_command(child, serial, "TOKEN:" + admin, "K32_OK token stored, rebooting")
    if child.wait(timeout=20) != 0:
        raise RuntimeError("S3 failed to reboot after setting the administrator token")
    return admin


def check_credentials(control, serial, admin, worker_cmd=None):
    wait_for("the protected API on the S3", lambda: request("/readyz", text=True, starting=True), control, timeout=150)
    request("/api/v1/nodes", expected=401)
    utc = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    console_command(control, serial, "TIME:" + utc, "K32_TIME ")
    cert = console_command(control, serial, "CERT", "K32_OK cert")
    pem = "".join(line.split("K32_CERT ", 1)[1].strip() + "\n" for line in cert.splitlines() if "K32_CERT " in line)
    context = ssl.create_default_context(cadata=pem)
    api = http.client.HTTPSConnection("127.0.0.1", API_PORT, context=context, timeout=25)

    def call(path, token, status=200, method="GET", body=None, accept=None):
        content = "application/merge-patch+json" if method == "PATCH" else "application/json"
        headers = {"Authorization": "Bearer " + token, "Content-Type": content}
        if accept:
            headers["Accept"] = accept + ",application/json"
        api.request(method, path, json.dumps(body) if body is not None else None, headers)
        reply = api.getresponse()
        payload = reply.read()
        if reply.status != status:
            raise RuntimeError(f"{method} {path} expected {status}, got {reply.status}")
        if accept and (reply.getheader("Content-Type") != accept or reply.getheader("Vary") != "Accept"):
            raise RuntimeError(f"Unexpected discovery headers for {path}")
        return json.loads(payload) if payload else None

    try:
        accounts = "/api/v1/namespaces/default/serviceaccounts"
        rbac = "/apis/rbac.authorization.k8s.io/v1/namespaces/default/"
        name = "monitor"
        call(accounts, admin, 201, "POST", {"metadata": {"name": name}})
        call(rbac + "roles", admin, 201, "POST", {
            "metadata": {"name": name}, "rules": [{"apiGroups": [""], "resources": ["pods"], "verbs": ["list"]}]})
        call(rbac + "rolebindings", admin, 201, "POST", {
            "metadata": {"name": name},
            "subjects": [{"kind": "ServiceAccount", "name": name, "namespace": "default"}],
            "roleRef": {"apiGroup": "rbac.authorization.k8s.io", "kind": "Role", "name": name}})
        token = call(accounts + "/monitor/token", admin, 201, "POST", {
            "kind": "TokenRequest", "apiVersion": "authentication.k8s.io/v1", "spec": {"expirationSeconds": 600}
        })["status"]["token"]
        v2 = "application/json;g=apidiscovery.k8s.io;v=v2;as=APIGroupDiscoveryList"
        core = call("/api", token, accept=v2)
        session = api.sock
        other = call("/apis", token, accept=v2)
        if session is None or api.sock is not session:
            raise RuntimeError("S3 dropped the TLS session between discovery requests")
        if (core["kind"] != "APIGroupDiscoveryList" or len(core["items"]) != 1
                or core["items"][0]["metadata"]["name"] != "" or other["kind"] != "APIGroupDiscoveryList"
                or not {"apps", "batch", "kube32.io", "rbac.authorization.k8s.io"}.issubset(
                    item["metadata"]["name"] for item in other["items"])):
            raise RuntimeError("Incomplete S3 API discovery")
        print("S3 streamed core and named discovery over one verified TLS connection", flush=True)
        if call(PODS, token)["kind"] != "PodList":
            raise RuntimeError("ServiceAccount could not list Pods")
        call("/api/v1/pods", token, 403)
        call("/api/v1/namespaces/default/secrets", token, 403)
        call(rbac + "rolebindings/monitor", admin, method="DELETE")
        call(PODS, token, 403)
        call(accounts + "/monitor", admin, method="DELETE")
        call(PODS, token, 401)
    finally:
        api.close()
    print("S3 verified TLS, scoped Pod access, RoleBinding removal and token revocation", flush=True)
    if worker_cmd:
        check_worker_tls(control, serial.parent, worker_cmd, pem, admin, call)
        api.close()


def check_worker_tls(control, work, worker_cmd, pem, admin, call):
    """Install the trust anchor before giving the C3 a bearer credential."""
    def configured(name, command, marker):
        with process(name, worker_cmd, work) as worker:
            uart = work / (name + ".uart")
            wait_for("C3 console before configuring " + name,
                     lambda: b"[WORKER] kubelet ->" in uart.read_bytes(), control, worker)
            status = console_command(worker, uart, "STATUS", "role=worker")
            identity = re.search(r"K32_STATUS node=(\S+)", status)
            if not identity:
                raise RuntimeError("C3 did not report a Node name")
            console_command(worker, uart, command, marker)
            if worker.wait(timeout=20) != 0:
                raise RuntimeError("C3 failed to reboot after configuring " + name)
            return identity[1]

    previous = configured("trust", f"APICA:{len(pem.encode())}\n{pem}", "K32_OK API trust stored, rebooting")
    credentials = "/apis/kube32.io/v1/workercredentials"
    grant = call(credentials, admin, 201, "POST", {"metadata": {"name": previous}})
    token = grant["status"]["token"]
    binding = grant["metadata"]["uid"] + "/" + grant["metadata"]["resourceVersion"]
    if token == admin or "status" in call(credentials + "/" + previous, admin):
        raise RuntimeError("Worker credential was not isolated")
    if configured("auth", "TOKEN:" + token, "K32_OK token stored, rebooting") != previous:
        raise RuntimeError("Worker name changed during enrollment")
    # Exercise the more memory-intensive re-registration path even when
    # running the TLS checks separately from the flash recovery tests.
    before = {"i2c.kube32.io/0x50": "bus-0", "test.kube32.io/rack": "west"}
    if any(n["metadata"]["name"] == previous for n in call("/api/v1/nodes", admin)["items"]):
        call("/api/v1/nodes/" + previous, admin, 200, "PATCH", {"metadata": {"labels": before}})
    else:
        call("/api/v1/nodes", admin, 201, "POST", {"metadata": {"name": previous, "labels": before}})
    with process("secure", worker_cmd, work) as worker:
        uart = work / "secure.uart"
        wait_for("the worker to load API trust from flash",
                 lambda: b"[WORKER] kubelet -> https://" in uart.read_bytes(), control, worker)
        status = console_command(worker, uart, "STATUS", "api_tls=on")
        expected = "api_ca_pem_sha256=" + hashlib.sha256(pem.encode()).hexdigest()
        if any(field not in status for field in ("api_tls=on", "auth=token", "worker_auth=scoped", expected)):
            raise RuntimeError("C3 did not enable TLS with the configured credential")
        console_command(worker, uart, "APICA:off", "K32_ERR clear the worker token before disabling HTTPS")
        console_command(worker, uart, "ROLE:auto", "K32_ERR clear the worker credential before changing roles")
        console_command(worker, uart, "NAME:other", "K32_ERR clear the worker credential before changing the name")

        def online():
            nodes = call("/api/v1/nodes", admin)["items"]
            for n in nodes:
                if (n["metadata"]["labels"].get("kube32.io/chip") == "esp32c3" and ready(n)
                        and n["metadata"]["annotations"].get("kube32.io/worker-credential") == binding
                        and not n.get("spec", {}).get("taints")):
                    return n["metadata"]["name"]

        node = wait_for("the C3 to register over verified HTTPS", online, control, worker, timeout=120)
        def labels_refreshed():
            labels = call("/api/v1/nodes/" + node, admin)["metadata"]["labels"]
            return "i2c.kube32.io/0x50" not in labels and labels.get("test.kube32.io/rack") == "west"

        wait_for("the C3 to retire only the stale peripheral label", labels_refreshed, control, worker)
        leases = "/apis/coordination.k8s.io/v1/namespaces/kube-node-lease/leases"

        def revision():
            return next((lease["metadata"]["resourceVersion"] for lease in call(leases, admin)["items"]
                         if lease["metadata"]["name"] == node), None)

        before = wait_for("a C3 Lease over HTTPS", revision, control, worker)
        call("/api/v1/nodes", token, 403)
        call("/api/v1/pods", token, 403)
        call(credentials, token, 403)
        secrets_path = "/api/v1/namespaces/default/secrets"
        site = secrets_path + "/worker-site"
        call(secrets_path, admin, 201, "POST", {"metadata": {"name": "worker-site"}, "data": {"site": "S0w="}})
        call(site, token, 403)
        name = "tls-echo"
        call(PODS, admin, 201, "POST", {
            "metadata": {"name": name}, "spec": {"nodeName": node, "terminationGracePeriodSeconds": 1,
                "containers": [{"name": "echo", "image": "embedded/echo",
                                "env": [{"name": "SITE", "valueFrom": {"secretKeyRef": {"name": "worker-site", "key": "site"}}}],
                                "resources": {"limits": {"memory": "32Ki", "cpu": "250m"}}}]}})
        wait_for("the authenticated worker to run an echo Pod",
                 lambda: ready(call(PODS + "/" + name, admin)), control, worker, timeout=120)
        wait_for("the authenticated worker to renew its Lease",
                 lambda: revision() not in (None, before), control, worker)
        if call(site, token)["data"]["site"] != "S0w=":
            raise RuntimeError("C3 could not read its assigned Pod's Secret")
        if request("/tls", pod=name).get("requests") != 1:
            raise RuntimeError("TLS-joined worker did not serve its Wasm Pod")
        uid = call(PODS + "/" + name, admin)["metadata"]["uid"]

        def measured():
            items = call("/apis/metrics.k8s.io/v1beta1/namespaces/default/pods", admin)["items"]
            return any(p["metadata"].get("uid") == uid and p["containers"][0]["name"] == "echo" and
                       {"cpu", "memory"} <= p["containers"][0]["usage"].keys() for p in items)

        wait_for("a matching C3 Pod UID, CPU and memory sample over HTTPS", measured, control, worker, timeout=120)
        monitor = work / "network.qmp"
        worker_link(monitor, False)
        try:
            wait_for("the S3 to withdraw the disconnected HTTPS worker",
                     lambda: not ready(call(PODS + "/" + name, admin)), control, worker, timeout=125)
        finally:
            worker_link(monitor, True)
        wait_for("the HTTPS worker to rejoin and restore readiness",
                 lambda: online() == node and ready(call(PODS + "/" + name, admin)), control, worker, timeout=125)
        if call(PODS + "/" + name, admin)["metadata"]["uid"] != uid or request("/tls", pod=name).get("requests") != 2:
            raise RuntimeError("Reconnecting over HTTPS lost the C3 Pod or its state")
        # Each board lives behind its own QEMU NAT. Address the same C3
        # listener via the S3's gateway and the host's forwarded port.
        node_path = "/api/v1/nodes/" + node
        endpoint = call(node_path, admin)["status"]
        request("/blobs", port=POD_PORT, text=True, expected=403)
        call(node_path, admin, 200, "PATCH", {
            "status": {"addresses": [{"type": "InternalIP", "address": "10.0.2.2"}],
                       "daemonEndpoints": {"kubeletEndpoint": {"Port": POD_PORT}}}})
        try:
            if "stores" not in call(node_path + "/proxy/blobs", admin):
                raise RuntimeError("S3 did not read the C3 storage inventory through the TLS kubelet proxy")
        finally:
            call(node_path, admin, 200, "PATCH", {
                "status": {k: endpoint[k] for k in ("addresses", "daemonEndpoints")}})
        print("S3 verified the C3 kubelet certificate for the storage proxy", flush=True)
        call(PODS + "/" + name, admin, method="DELETE")
        wait_for("the authenticated worker to release its Pod",
                 lambda: not any(p["metadata"]["name"] == name for p in call(PODS, admin)["items"]), control, worker)
        call(site, token, 403)
        call(site, admin, method="DELETE")
        check_serial_api(worker, uart, token, node)
        call(credentials + "/" + node, admin, method="DELETE")
        call(node_path, token, 401)
        call(node_path + "/proxy/blobs", admin, 503)
        if token.encode() in uart.read_bytes() or admin.encode() in uart.read_bytes():
            raise RuntimeError("Worker printed a credential")
        print("S3 enforced C3 Pod assignments and revoked both directions of access", flush=True)
        report = console_command(worker, uart, "TASKS", "K32_OK tasks")
        for task in ("k32_kubelet", "k32_kubelet_hb", "k32_pod_w0", "udp_ipc_rx", "k32_relay", "k32_cluster"):
            match = re.search(r"K32_TASK " + task + r"\s+.*stack_free=\s*(\d+)", report)
            if not match or int(match[1]) < 1024:
                raise RuntimeError(f"C3 stack margin below 1 KiB or missing for {task}")
            print(match[0], flush=True)
        status = console_command(worker, uart, "STATUS", "api_tls=on")
        minimum = re.search(r"min_free_heap=(\d+)", status)
        if not minimum:
            raise RuntimeError("C3 did not report its minimum free heap")
        if int(minimum[1]) < 8192:
            raise RuntimeError(f"C3 TLS worker has only {minimum[1]} bytes of internal heap headroom")
        print("C3 minimum free heap", minimum[1], flush=True)
        print("C3 joined the S3 over verified TLS, renewed a Lease and ran a Wasm Pod", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--control-flash", type=Path, default=Path("build-qemu-s3/flash-merged.bin"))
    parser.add_argument("--flash", type=Path, default=Path("build-qemu/flash-merged.bin"))
    parser.add_argument("--control-qemu", help="path to Espressif qemu-system-xtensa")
    parser.add_argument("--qemu", help="path to Espressif qemu-system-riscv32")
    parser.add_argument("--partitions", type=int, default=2, help="worker link loss and recovery cycles (default 2)")
    args = parser.parse_args()
    if args.partitions < 1:
        parser.error("--partitions must be positive")
    for port in (API_PORT, POD_PORT, INGRESS_PORT):
        with socket.socket() as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("127.0.0.1", port))

    with tempfile.TemporaryDirectory(prefix="kube32-qemu-") as temp:
        work = Path(temp)
        control_cmd = emulator("esp32s3", args.control_flash, work, args.control_qemu)
        worker_cmd = emulator("esp32c3", args.flash, work, args.qemu)
        maps = "/api/v1/namespaces/default/configmaps"
        with process("esp32s3", control_cmd, work) as control:
            cp = wait_for("the FreeRTOS/xtensa control plane", control_ready, control, timeout=150)
            check_list_watch(maps)
            with process("esp32c3", worker_cmd, work) as worker:
                exercise(control, worker, cp, work / "network.qmp", args.partitions)
                pod_uid = serve_local(control, cp)
            budget = request(BUDGETS, "POST", {
                "apiVersion": "policy/v1", "kind": "PodDisruptionBudget", "metadata": {"name": "local"},
                "spec": {"minAvailable": 1, "selector": {"matchLabels": {"app": "echo"}}},
            })
            check_quota(control)
            namespace_uid = begin_namespace_cleanup()
            # json.dumps sends ASCII escapes, including pairs of UTF-16 code
            # units. Compare the recovered values with the original strings.
            offsets = {"value": "saved", "site": "吉隆坡 🇲🇾", "label": "Suhu 🌡️ 28°C"}
            # Stop the VM immediately after the acknowledgement. No graceful
            # shutdown or final flush. Keep the same emulated flash and eFuses.
            saved = request(maps, "POST", {"kind": "ConfigMap", "apiVersion": "v1",
                                           "metadata": {"name": "telemetry-offsets"}, "data": offsets})
            control.kill()
            control.wait(timeout=5)
        with process("recovery", control_cmd, work) as control:
            restored = wait_for("S3 journal recovery", control_ready, control, timeout=150)
            after = request(maps + "/telemetry-offsets")
            if (restored != cp or saved["metadata"]["uid"] != after["metadata"]["uid"]
                    or after["data"] != offsets or saved["data"] != offsets):
                raise RuntimeError("An acknowledged ConfigMap did not survive a control-plane restart")
            if request(PODS + "/local")["metadata"]["uid"] != pod_uid:
                raise RuntimeError("The recovered Pod identity changed")
            ingress(control, "/echo/after")
            if request(BUDGETS + "/local")["metadata"]["uid"] != budget["metadata"]["uid"]:
                raise RuntimeError("The recovered disruption budget identity changed")
            request(PODS + "/local/eviction", "POST", {"kind": "Eviction", "apiVersion": "policy/v1"}, expected=429)
            finish_namespace_cleanup(control, namespace_uid)
            check_quota(control, recovered=True)
            admin = enable_credentials(control, work / "recovery.uart")
        with process("access", control_cmd, work) as control:
            check_credentials(control, work / "access.uart", admin, worker_cmd)
    print("ESP32-S3 control plane, ESP32-C3 worker and flash recovery passed")


if __name__ == "__main__":
    main()
