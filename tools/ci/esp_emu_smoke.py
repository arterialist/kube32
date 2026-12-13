#!/usr/bin/env python3
"""Exercise an ESP32-S3 production build, both OTA slots and its serial API in esp-emu."""

import argparse
import base64
import hashlib
import http.client
import io
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import zlib

FIRMWARE = "/apis/kube32.io/v1/firmware"
ROLLOUTS = FIRMWARE + "rollouts"
BUDGETS = "/apis/policy/v1/namespaces/default/poddisruptionbudgets"
PODS = "/api/v1/namespaces/default/pods"
CLAIMS = "/api/v1/namespaces/default/persistentvolumeclaims"
QUOTAS = "/api/v1/namespaces/default/resourcequotas"
LIMITS = "/api/v1/namespaces/default/limitranges"
JOBS = "/apis/batch/v1/namespaces/default/jobs"
CRONJOBS = "/apis/batch/v1/namespaces/default/cronjobs"
DAEMONSETS = "/apis/apps/v1/namespaces/default/daemonsets"


def connect(emulator, port):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline and emulator.poll() is None:
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=90)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return sock
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"UART unavailable, esp-emu exit status {emulator.poll()}")


class Response:
    """Present one length-delimited K32_RESP to the HTTP parser."""

    def __init__(self, data):
        self.data = data

    def makefile(self, *args, **kwargs):
        return io.BytesIO(self.data)


class Board:
    def __init__(self, sock, reader):
        self.sock = sock
        self.reader = reader

    def until(self, token, tasks=None):
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            line = self.reader.readline()
            if not line:
                raise RuntimeError(f"UART closed waiting for {token!r}")
            if any(word in line for word in (b"Guru Meditation", b"panic'ed", b"abort() was called",
                                             b"watchdog got triggered", b"K32_ERR")):
                raise RuntimeError(line.decode(errors="replace").strip())
            if b"[FIRMWARE]" in line or b"[STORE] journal" in line:
                print(line.decode(errors="replace").strip(), flush=True)
            if tasks is not None and line.startswith(b"K32_TASK "):
                tasks[line.split()[1]] = int(line.split(b"stack_free=")[1].split()[0])
            if token in line:
                return line.split(token, 1)[1]
        raise TimeoutError(f"Missing UART output {token!r}")

    def tasks(self):
        self.sock.sendall(b"K32_CMD:TASKS\n")
        tasks = {}
        self.until(b"K32_OK tasks", tasks)
        if not any(name.startswith(b"k32_kubelet") for name in tasks):
            raise RuntimeError(f"Incomplete FreeRTOS task snapshot: {tasks}")
        return tasks

    def api_headroom(self):
        workers = [free for name, free in self.tasks().items() if name.startswith(b"k32_api_w")]
        if not workers or min(workers) < 1024:
            raise RuntimeError(f"Low API worker stack reserve: {workers}")
        print(f"API workers kept at least {min(workers)} bytes of free stack", flush=True)

    def request(self, path, method="GET", body=b"", *, expected=200, port=6443, text=False, pod=None, apply=False):
        target = ""
        if pod:
            port = 7000
            target = f"X-Kube32-Pod: default/{pod}\r\n"
        binary = isinstance(body, bytes)
        if not binary:
            body = json.dumps(body).encode()
        media = "application/octet-stream" if binary else "application/json"
        if method == "PATCH":
            media = "application/apply-patch+yaml" if apply else "application/merge-patch+json"
        raw = (f"{method} {path} HTTP/1.1\r\nHost: localhost\r\n{target}Content-Type: {media}\r\n"
               f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n").encode() + body
        self.sock.sendall(f"K32_HTTP {port} {len(raw)} {zlib.crc32(raw):08x}\n".encode() + raw)
        size = int(self.until(b"K32_RESP "))
        reply = http.client.HTTPResponse(Response(self.reader.read(size)))
        reply.begin()
        data = reply.read()
        if reply.status != expected:
            raise RuntimeError(f"{method} {path} returned {reply.status}: {data[:500]!r}")
        if text:
            return data.decode()
        return json.loads(data) if data else None

    def wait(self, description, path, test):
        print("Waiting for", description, flush=True)
        deadline = time.monotonic() + 150
        last = None
        while time.monotonic() < deadline:
            last = self.request(path)
            if test(last):
                return last
            time.sleep(0.6)
        raise TimeoutError(f"Timed out waiting for {description}: {last.get('status')}")

    def boot(self):
        self.until(b"[POD] 2 pod worker")
        nodes = self.wait("a Ready S3", "/api/v1/nodes", lambda obj: len(obj["items"]) == 1 and ready(obj["items"][0]))
        return nodes["items"][0]["metadata"]

    def join_wifi(self):
        # Credentials for the private access point emulated in this process.
        self.sock.sendall(b"K32_CMD:WIFI:kube32-lab:kube32-emu-lab\n")
        self.until(b"K32_OK wifi stored")
        self.until(b"[NET] uplink up")
        meta = self.boot()
        self.wait("Wi-Fi DHCP address on the Node", "/api/v1/nodes/" + meta["name"],
                  lambda n: {"type": "InternalIP", "address": "10.0.2.2"} in n["status"]["addresses"])
        return meta

    def stage(self, image):
        data = image.read_bytes()
        sha = hashlib.sha256(data).hexdigest()
        print(f"Staging {len(data)} bytes ({sha[:12]})", flush=True)
        size = 32 * 1024
        for pos in range(0, len(data), size):
            path = f"{FIRMWARE}/image?offset={pos}&size={len(data)}&sha256={sha}"
            st = self.request(path, "PUT", data[pos:pos + size])["status"]
            if st["received"] != min(pos + size, len(data)):
                raise RuntimeError(f"Wrong firmware range: {st}")
        if st["phase"] != "Staged" or st["sha256"] != sha:
            raise RuntimeError(f"Unexpected staged image: {st}")
        return sha

    def rollout(self, name, sha, paused):
        return self.request(ROLLOUTS, "POST", {
            "apiVersion": "kube32.io/v1", "kind": "FirmwareRollout", "metadata": {"name": name},
            "spec": {"sha256": sha, "nodeSelector": {"kube32.io/chip": "esp32s3"}, "paused": paused},
        }, expected=201)

    def phase(self, rollout, desired):
        def observed(obj):
            st = obj.get("status", {})
            if obj["metadata"]["uid"] != rollout["metadata"]["uid"]:
                raise RuntimeError("The rollout was replaced")
            if st.get("phase") in ("Failed", "Complete") and st["phase"] != desired:
                raise RuntimeError(f"Unexpected final state: {st}")
            return st.get("phase") == desired and st.get("observedGeneration") == obj["metadata"]["generation"]

        return self.wait(desired, ROLLOUTS + "/" + rollout["metadata"]["name"], observed)["status"]


def ready(obj):
    return any(c.get("type") == "Ready" and c.get("status") == "True" for c in obj.get("status", {}).get("conditions", []))


def interrupt_guest(board):
    # (module (func (export "app_main") (result i32) (loop br 0) i32.const 0))
    # There is no native import to wake or gas check to trip.
    code = bytes.fromhex("0061736d01000000 0105016000017f 03020100 070c01086170705f6d61696e0000"
                         " 0a0b01090003400c000b41000b")
    spinner = {
        "apiVersion": "v1", "kind": "Pod",
        "metadata": {"name": "spin", "annotations": {"kube32.io/execution-budget": "off",
                                                      "kube32.io/wasm-base64": base64.b64encode(code).decode()}},
        "spec": {"restartPolicy": "Never", "terminationGracePeriodSeconds": 1,
                 "containers": [{"name": "spin", "image": "wasm://inline/spin",
                                 "resources": {"limits": {"memory": "16Ki", "cpu": "100m"}}}]},
    }
    board.request(PODS, "POST", spinner, expected=201)
    path = PODS + "/spin"
    board.wait("the unmetered Wasm loop", path, ready)
    worker = next((name for name in board.tasks() if name.startswith(b"pod_default/sp")), None)
    if not worker:
        raise RuntimeError("The loop did not start a Pod task")
    # Measure the guest's own FreeRTOS task, not the speed at which the
    # host runs the emulator. The first heartbeat only establishes a baseline.
    def measured(samples):
        for obj in samples["items"]:
            if obj["metadata"]["name"] == "spin" and "cpu" in obj["containers"][0]["usage"]:
                return True
        return False

    samples = board.wait("CPU accounting for the 100m loop", "/apis/metrics.k8s.io/v1beta1/namespaces/default/pods",
                         measured)
    cpu = next(item["containers"][0]["usage"]["cpu"] for item in samples["items"] if item["metadata"]["name"] == "spin")
    if not cpu.endswith("n") or not 5_000_000 <= int(cpu[:-1]) <= 175_000_000:
        raise RuntimeError(f"Unexpected CPU usage for the 100m loop: {cpu}")
    print(f"FreeRTOS measured {cpu} for a Wasm loop limited to 100m", flush=True)
    board.request(path, "DELETE")
    board.wait("the Pod and its FreeRTOS task to exit", PODS,
               lambda obj: not obj["items"] and worker not in board.tasks())
    print("Unmetered Pod removed and FreeRTOS task reclaimed", flush=True)
    autoscale_guest(board, spinner)


def autoscale_guest(board, spinner):
    # A second copy of the same loop must start from measured FreeRTOS
    # task time. Change only the CPU target to release the extra task again.
    sets = "/apis/apps/v1/namespaces/default/statefulsets"
    hpas = "/apis/autoscaling/v2/namespaces/default/horizontalpodautoscalers"
    labels = {"app": "busy"}
    del spinner["spec"]["restartPolicy"]
    path = sets + "/busy?fieldManager=fleet"
    manifest = {
        "apiVersion": "apps/v1", "kind": "StatefulSet", "metadata": {"name": "busy"},
        "spec": {"replicas": 1, "serviceName": "workers", "selector": {"matchLabels": labels},
                 "template": {"metadata": {"labels": labels, "annotations": spinner["metadata"]["annotations"]},
                              "spec": spinner["spec"]}},
    }
    board.request(path, "PATCH", manifest, expected=201, apply=True)

    def cpu_metrics(pct):
        return [{"type": "Resource", "resource": {"name": "cpu",
                 "target": {"type": "Utilization", "averageUtilization": pct}}}]

    board.request(hpas, "POST", {
        "apiVersion": "autoscaling/v2", "kind": "HorizontalPodAutoscaler", "metadata": {"name": "busy"},
        "spec": {"scaleTargetRef": {"apiVersion": "apps/v1", "kind": "StatefulSet", "name": "busy"},
                 "minReplicas": 1, "maxReplicas": 2, "metrics": cpu_metrics(25),
                 "behavior": {"scaleDown": {"stabilizationWindowSeconds": 0}}},
    }, expected=201)
    board.wait("a second CPU-driven replica", sets + "/busy", lambda s: s.get("status", {}).get("readyReplicas") == 2)
    conflict = board.request(path, "PATCH", manifest, expected=409, apply=True)
    if ".spec.replicas" not in conflict["message"] or "horizontal-pod-autoscaler" not in conflict["message"]:
        raise RuntimeError(f"Missing scale field conflict: {conflict}")
    del manifest["spec"]["replicas"]
    applied = board.request(path, "PATCH", manifest, apply=True)
    if applied["spec"]["replicas"] != 2:
        raise RuntimeError("Reapplying a template overwrote the autoscaler's desired replicas")
    print("FreeRTOS preserved the HPA's scale across server-side apply", flush=True)
    board.api_headroom()
    high = board.request(hpas + "/busy")["status"]["currentMetrics"][0]["resource"]["current"]["averageUtilization"]
    board.request(hpas + "/busy", "PATCH", {"spec": {"metrics": cpu_metrics(500)}})
    board.wait("scale down using both CPU readings", sets + "/busy",
               lambda s: s["spec"]["replicas"] == 1 and s["status"]["readyReplicas"] == 1)
    low = board.request(hpas + "/busy")["status"]["currentMetrics"][0]["resource"]["current"]["averageUtilization"]
    if high <= 25 or low > 250:
        raise RuntimeError(f"Unexpected CPU-driven scaling: {high}% then {low}%")
    board.request(hpas + "/busy", "DELETE")
    board.request(sets + "/busy", "DELETE")
    board.wait("both busy Pods to exit", PODS, lambda obj: not obj["items"])
    print(f"ESP32-S3 scaled a StatefulSet 1 -> 2 -> 1 at {high}%/25% and {low}%/500%", flush=True)


def indexed_job(board):
    batch = json.loads((Path(__file__).resolve().parents[2] / "examples" / "indexed-job.json").read_text())
    batch["spec"]["suspend"] = True
    created = board.request(JOBS, "POST", batch, expected=201)
    name = created["metadata"]["name"]
    path = JOBS + "/" + name

    def has_condition(obj, condition):
        for c in obj.get("status", {}).get("conditions", []):
            if c["status"] == "True" and c["type"] == "Failed":
                raise RuntimeError(f"Indexed Job failed: {obj['status']}")
            if c["type"] == condition and c["status"] == "True":
                return True
        return False

    board.wait("the suspended Job", path, lambda obj: has_condition(obj, "Suspended"))
    if board.request(PODS)["items"]:
        raise RuntimeError("The suspended Job started a Pod")
    board.request(path, "PATCH", {"spec": {"suspend": False}})
    result = board.wait("four completed indexes", path, lambda obj: has_condition(obj, "Complete"))
    if result["status"]["completedIndexes"] != "0-3":
        raise RuntimeError(f"Unexpected Job result: {result['status']}")
    answers = ("13 peak=16", "4 peak=5", "42 peak=44", "75 peak=90")
    pods = board.request(PODS)["items"]
    if len(pods) != len(answers):
        raise RuntimeError("Wrong number of Job Pods")
    for pod in pods:
        i = int(pod["metadata"]["labels"]["batch.kubernetes.io/job-completion-index"])
        log = board.request(PODS + "/" + pod["metadata"]["name"] + "/log", text=True)
        if pod["status"]["phase"] != "Succeeded" or f"CHANNEL_{i} mean={answers[i]}" not in log:
            raise RuntimeError(f"Index {i} returned the wrong result: {log[:300]}")
    board.request(path, "PATCH", {"spec": {"ttlSecondsAfterFinished": 0}})
    board.wait("Job cleanup", JOBS, lambda obj: not obj["items"])
    board.wait("Job Pod cleanup", PODS, lambda obj: not obj["items"])
    print("Indexed Rust Job, suspension, outputs and TTL cleanup passed", flush=True)


def scheduled_job(board):
    # On isolated networks DHCP can work without a route to an NTP server.
    # Seed the board once from the host. An already-set clock stays put.
    board.sock.sendall(time.strftime("K32_CMD:TIME:%Y-%m-%dT%H:%M:%SZ\n", time.gmtime()).encode())
    now = board.until(b"K32_TIME ").strip()
    if not now.endswith(b"Z"):
        raise RuntimeError(f"No usable wall clock: {now!r}")
    board.sock.sendall(b"K32_CMD:TIME:2020-01-01T00:00:00Z\n")
    if board.until(b"K32_TIME ").strip().startswith(b"2020-"):
        raise RuntimeError("The serial console overwrote a running clock")
    cron = json.loads((Path(__file__).resolve().parents[2] / "examples" / "scheduled-job.json").read_text())
    cron["spec"]["schedule"] = "* * * * *"
    created = board.request(CRONJOBS, "POST", cron, expected=201)["metadata"]
    path = CRONJOBS + "/" + created["name"]
    result = board.wait("a scheduled Job at the next minute", path,
                        lambda obj: obj.get("status", {}).get("lastScheduleTime"))
    board.request(path, "PATCH", {"spec": {"suspend": True}})
    board.wait("CronJob completion while suspended", path,
               lambda obj: obj["status"].get("lastSuccessfulTime") and not obj["status"].get("active"))
    jobs = board.request(JOBS)["items"]
    if len(jobs) != 1:
        raise RuntimeError(f"Expected one scheduled Job, got {len(jobs)}")
    meta = jobs[0]["metadata"]
    scheduled = result["status"]["lastScheduleTime"]
    if (meta["ownerReferences"][0]["uid"] != created["uid"] or
            meta["annotations"]["batch.kubernetes.io/cronjob-scheduled-timestamp"] != scheduled):
        raise RuntimeError("Wrong scheduled time or CronJob owner")
    pod = board.request(PODS)["items"][0]
    log = board.request(PODS + "/" + pod["metadata"]["name"] + "/log", text=True)
    if "CHANNEL_0 mean=13 peak=16" not in log:
        raise RuntimeError(f"Unexpected scheduled sample: {log[:200]}")
    board.request(path, "DELETE")
    board.wait("CronJob cascade to Jobs", JOBS, lambda obj: not obj["items"])
    board.wait("CronJob cascade to Pods", PODS, lambda obj: not obj["items"])
    print(f"Scheduled Rust sample at {scheduled}, suspension and cascade passed", flush=True)


def check_http_responses(board):
    # A tiny echo instance keeps serving after rejecting an input that
    # cannot fit its actual sub-page allocation.
    name = "tiny"
    pod = {"metadata": {"name": name}, "spec": {"restartPolicy": "Never", "terminationGracePeriodSeconds": 0,
           "containers": [{"name": "echo", "image": "embedded/echo", "resources": {"limits": {"memory": "4Ki"}}}]}}
    board.request(PODS, "POST", pod, expected=201)
    board.wait("the 4 KiB echo Pod", PODS + "/" + name, ready)
    if board.request("/first", pod=name).get("requests") != 1:
        raise RuntimeError("Missing initial response")
    if board.request("/large", "POST", b"x" * 1536, pod=name, expected=413).get("error") != "too_large":
        raise RuntimeError("An oversized input must fail before the guest is called")
    if board.request("/second", pod=name).get("requests") != 2:
        raise RuntimeError("Lost the Pod after rejecting an oversized input")
    board.request(PODS + "/" + name, "DELETE")
    board.wait("the small Pod to exit", PODS, lambda obj: not obj["items"])

    # k32_alloc returns 1024. k32_handle begins a 200, writes the first
    # five bytes of the request block, then executes unreachable.
    code = bytes.fromhex(
        "0061736d01000000 011c0560037f7f7f0060047f7f7f7f0060027f7f017f60000060017f017f"
        " 02540403656e760e6b33325f726573705f626567696e000003656e760f6b33325f726573705f6865616465720001"
        " 03656e760e6b33325f726573705f7772697465000203656e760c6b33325f726573705f656e640003"
        " 0303020402050401010101072303096b33325f616c6c6f6300040a6b33325f68616e646c650005066d656d6f72790200"
        " 0a2a0205004180080b220041c801410041001000200041032000410310012000410510021a00100341c8010b")
    name = "interrupted"
    pod["metadata"] = {"name": name, "annotations": {"kube32.io/wasm-base64": base64.b64encode(code).decode()}}
    pod["spec"]["containers"][0]["image"] = "inline/interrupted"
    board.request(PODS, "POST", pod, expected=201)
    board.wait("a request handler that traps", PODS + "/" + name, ready)
    if board.request("/trap", pod=name, expected=500).get("error") != "pod_failure":
        raise RuntimeError("Expected a complete error response after a guest trap")
    board.request(PODS + "/" + name, "DELETE")
    board.wait("the interrupted Pod to exit", PODS, lambda obj: not obj["items"])
    print("FreeRTOS served a 4 KiB echo Pod, rejected oversized input and discarded a trapped reply", flush=True)


def failed_probe(board):
    # Echo returns 404 for a missing asset. The board itself remains healthy.
    path = PODS + "/unhealthy"
    board.request(PODS, "POST", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "unhealthy"},
        "spec": {"restartPolicy": "Never", "containers": [{
            "name": "echo", "image": "wasm://embedded/echo:v1",
            "resources": {"requests": {"memory": "32Ki"}},
            "livenessProbe": {"httpGet": {"port": 8080, "path": "/ui/missing"}, "periodSeconds": 1, "failureThreshold": 2},
        }]},
    }, expected=201)
    result = board.wait("a failing liveness probe", path, lambda p: p.get("status", {}).get("phase") == "Failed")
    state = result["status"]["containerStatuses"][0]["state"]["terminated"]
    if ready(result) or state.get("reason") != "LivenessProbeFailed" or "404" not in state.get("message", ""):
        raise RuntimeError(f"Wrong probe result: {result['status']}")
    board.request(path, "DELETE")
    board.wait("failed container cleanup", PODS, lambda obj: not obj["items"])


def temperature_daemonset(board, node):
    manifest = json.loads((Path(__file__).resolve().parents[2] / "examples" / "board-temperature.json").read_text())
    path = DAEMONSETS + "/" + manifest["metadata"]["name"]
    board.request(DAEMONSETS, "POST", manifest, expected=201)

    def available(obj):
        status = obj.get("status", {})
        return (status.get("observedGeneration") == obj["metadata"]["generation"]
                and status.get("updatedNumberScheduled") == status.get("numberAvailable") == 1)

    def sample(pod):
        reading = board.request("/", pod=pod["metadata"]["name"])
        if (reading["node"] != node or reading["device"] != "chip-temp-" + node or not reading["ok"]
                or not isinstance(reading["readings"]["temperature_c"], (int, float))):
            raise RuntimeError(f"Unexpected emulated sensor response: {reading}")
        return reading["uptime_ms"]

    board.wait("an available temperature sensor", path, available)
    old = board.request(PODS)["items"][0]
    stamp = sample(old)
    container = manifest["spec"]["template"]["spec"]["containers"][0]
    container["readinessProbe"]["httpGet"]["path"] = "/missing"
    board.request(path, "PATCH", {"spec": manifest["spec"]})

    def stalled(obj):
        group = obj["items"]
        if len(group) != 2:
            return False
        for p in group:
            if p["metadata"]["uid"] == old["metadata"]["uid"]:
                if not ready(p) or "deletionTimestamp" in p["metadata"]:
                    raise RuntimeError("The serving sensor was taken down before its replacement was available")
            elif p.get("status", {}).get("phase") != "Running" or ready(p):
                return False
        return sample(old) > stamp

    board.wait("a stalled surge with new readings from the original sensor", PODS, stalled)
    if available(board.request(path)):
        raise RuntimeError("The failing sensor was counted as updated")
    container["readinessProbe"]["httpGet"]["path"] = "/"
    manifest["spec"]["template"]["metadata"]["labels"]["revision"] = "fixed"
    board.request(path, "PATCH", {"spec": manifest["spec"]})
    board.wait("a healthy second sensor revision", path, available)
    current = board.request(PODS)["items"]
    if len(current) != 1 or current[0]["metadata"]["labels"].get("revision") != "fixed":
        raise RuntimeError("The sensor rollout did not converge")
    sample(current[0])
    board.request(path, "DELETE")
    board.wait("DaemonSet Pod cleanup", PODS, lambda obj: not obj["items"])
    print("Temperature sensor handoff and readiness on ESP32-S3 passed", flush=True)


def record_boot(board, node, earlier=None):
    # Recreate the StatefulSet on each firmware. Only the retained PVC
    # and its file on the production FAT partition span the three boots.
    example = Path(__file__).resolve().parents[2] / "examples" / "stateful"
    sets = "/apis/apps/v1/namespaces/default/statefulsets"
    board.request(sets, "POST", json.loads((example / "recorder.json").read_text(encoding="utf-8")), expected=201)
    board.wait("one available recorder", sets + "/recorder",
               lambda obj: obj.get("status", {}).get("availableReplicas") == 1)
    path = CLAIMS + "/data-recorder-0"
    claim = board.request(path)
    meta = claim["metadata"]
    pod = board.request(PODS + "/recorder-0")
    if (claim["status"]["phase"] != "Bound" or pod["metadata"]["annotations"]["kube32.io/volume-uid"] != meta["uid"] or
            meta["annotations"]["volume.kubernetes.io/selected-node"] != node or
            meta["annotations"]["kube32.io/volume-medium"] != "flash"):
        raise RuntimeError("Unexpected local volume binding")
    if not earlier:
        board.request(path, "PATCH", {"metadata": {"uid": meta["uid"], "finalizers": ["sampling.example.org/archive"]}})
    lines = board.request("/log", pod="recorder-0", text=True).splitlines()
    if not lines or not lines[-1].startswith("boot at uptime_ms=") or lines[:-1] != (earlier or []):
        raise RuntimeError(f"Local volume contents changed across firmware restart: {lines}")
    board.request(sets + "/recorder", "DELETE")
    board.wait("the recorder to exit", PODS, lambda obj: all(p["metadata"]["name"] != "recorder-0" for p in obj["items"]))
    print(f"ESP32-S3 StatefulSet volume contains {len(lines)} boot records", flush=True)
    return lines


def exercise(board, initial, upgrade):
    board.boot()
    node = board.join_wifi()
    node_path = "/api/v1/nodes/" + node["name"]
    module = (Path(__file__).resolve().parents[2] / "images" / "echo.wasm").read_bytes()
    pinned = "embedded/echo@sha256:" + hashlib.sha256(module).hexdigest()
    if node["annotations"]["kube32.io/firmware-sha256"] != hashlib.sha256(initial.read_bytes()).hexdigest():
        raise RuntimeError("Unexpected initial firmware")
    interrupt_guest(board)
    scheduled_job(board)
    indexed_job(board)
    check_http_responses(board)
    failed_probe(board)
    temperature_daemonset(board, node["name"])
    boots = record_boot(board, node["name"])
    board.request(LIMITS, "POST", {
        "metadata": {"name": "runtime"}, "spec": {"limits": [
            {"type": "Container", "default": {"memory": "64Ki", "cpu": "500m"},
             "defaultRequest": {"memory": "32Ki", "cpu": "125m"}},
            {"type": "PersistentVolumeClaim", "max": {"storage": "64Ki"}},
        ]},
    }, expected=201)
    quota = board.request(QUOTAS, "POST", {
        "kind": "ResourceQuota", "apiVersion": "v1", "metadata": {"name": "board"},
        "spec": {"hard": {"pods": "2", "requests.memory": "512Ki", "requests.storage": "64Ki",
                          "requests.cpu": "250m", "limits.cpu": "1"}},
    }, expected=201)
    pod = board.request(PODS + "/echo?fieldManager=installer", "PATCH", {
        "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "echo", "labels": {"app": "echo"}},
        "spec": {"containers": [{"name": "echo", "image": pinned,
                                 "startupProbe": {"httpGet": {"path": "/healthz", "port": 8080}, "periodSeconds": 1},
                                 "readinessProbe": {"httpGet": {"path": "/healthz", "port": 8080},
                                                    "periodSeconds": 1, "successThreshold": 2}}]},
    }, expected=201, apply=True)

    def check_pod():
        images = board.request(node_path)["status"]["images"]
        if not any(pinned in image["names"] and image["sizeBytes"] == len(module) for image in images):
            raise RuntimeError("The board did not register its embedded echo image")
        current = board.wait("the original Wasm Pod", PODS + "/echo", ready)
        if current["metadata"]["uid"] != pod["metadata"]["uid"] or current["spec"]["nodeName"] != node["name"]:
            raise RuntimeError("The S3 lost the Pod or its binding")
        refusal = board.request(PODS + "/echo?fieldManager=other", "PATCH", {
            "apiVersion": "v1", "kind": "Pod", "metadata": {"name": "echo", "labels": {"app": "different"}},
        }, apply=True, expected=409)
        cause = refusal["details"]["causes"][0]
        if cause["field"] != ".metadata.labels.app" or "installer" not in cause["message"]:
            raise RuntimeError(f"Lost field ownership on the S3: {refusal}")
        board.api_headroom()
        if current["status"]["containerStatuses"][0]["imageID"] != pinned.split("@")[1]:
            raise RuntimeError("The S3 loaded different module bytes after reboot")
        resources = current["spec"]["containers"][0]["resources"]
        if resources["requests"]["memory"] != "32Ki" or resources["limits"]["memory"] != "64Ki":
            raise RuntimeError(f"The S3 lost the default memory request or limit: {resources}")
        if resources["requests"]["cpu"] != "125m" or resources["limits"]["cpu"] != "500m":
            raise RuntimeError(f"The S3 lost the default CPU request or limit: {resources}")
        oversized = board.request(PODS, "POST", {
            "metadata": {"name": "above-default"},
            "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                     "resources": {"requests": {"memory": "65537"}}}]},
        }, expected=403)
        if "LimitRange" not in oversized.get("message", ""):
            raise RuntimeError(f"The default limit did not survive reboot: {oversized}")
        budget = board.wait("live quota usage", QUOTAS + "/board", lambda q: q["status"]["used"]["pods"] == "1")
        if (budget["metadata"]["uid"] != quota["metadata"]["uid"] or
                budget["status"]["used"]["requests.cpu"] != "125m" or budget["status"]["used"]["limits.cpu"] != "500m" or
                budget["status"]["used"]["requests.storage"] != "64Ki"):
            raise RuntimeError("The S3 lost its CPU or storage accounting")
        rejected = board.request(PODS, "POST", {
            "metadata": {"name": "too-large"},
            "spec": {"containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                                     "resources": {"limits": {"memory": "512Ki"}}}]},
        }, expected=403)
        if rejected.get("reason") != "Forbidden" or "requests.memory" not in rejected.get("message", ""):
            raise RuntimeError(f"Unexpected memory quota response: {rejected}")
        print("ESP32-S3 accounted for the live Pod and retained flash claim", flush=True)

    check_pod()
    board.request(BUDGETS, "POST", {
        "kind": "PodDisruptionBudget", "apiVersion": "policy/v1", "metadata": {"name": "local"},
        "spec": {"minAvailable": 1, "selector": {"matchLabels": {"app": "echo"}}},
    }, expected=201)
    sha = board.stage(upgrade)
    rollout = board.rollout("upgrade", sha, paused=True)
    paused = board.phase(rollout, "Paused")
    if paused["targets"] != {node["name"]: node["uid"]}:
        raise RuntimeError(f"Wrong Node selected: {paused}")
    board.request(ROLLOUTS + "/upgrade", "PATCH", {"spec": {"paused": False}})
    blocked = board.phase(rollout, "Blocked")
    if "default/local" not in blocked["message"] or "kube32.io/firmware" in board.request(node_path)["metadata"]["annotations"]:
        raise RuntimeError(f"The Pod was not protected: {blocked}")
    board.request(BUDGETS + "/local", "PATCH", {"spec": {"minAvailable": 0}})
    board.until(b"[FIRMWARE] rebooting into ota_1")
    board.boot()
    st = board.phase(rollout, "Complete")
    meta = board.request(node_path)["metadata"]
    ann = meta["annotations"]
    if (st["updatedNodes"] != 1 or meta["uid"] != node["uid"] or ann["kube32.io/firmware-slot"] != "ota_1" or
            ann["kube32.io/firmware-sha256"] != sha or ann["kube32.io/firmware-state"] != "Confirmed" or
            board.request("/version")["kube32Version"] != st["version"] or board.request(FIRMWARE)["status"]["phase"] != "Empty"):
        raise RuntimeError(f"The S3 did not confirm the new firmware: {st}")
    check_pod()

    boots = record_boot(board, node["name"], boots)
    # Reinstall the first image and reset it before its Ready interval has
    # elapsed. The ESP-IDF bootloader must boot the confirmed slot instead.
    attempted = board.stage(initial)
    retry = board.rollout("rollback", attempted, paused=False)
    board.until(b"[FIRMWARE] rebooting into ota_0")
    board.until(b"[POD] 2 pod worker")
    board.sock.sendall(b"K32_CMD:REBOOT\n")
    board.until(b"K32_OK rebooting")
    board.boot()
    board.phase(retry, "Failed")
    ann = board.request(node_path)["metadata"]["annotations"]
    if (ann["kube32.io/firmware-slot"] != "ota_1" or ann["kube32.io/firmware-sha256"] != sha or
            ann["kube32.io/firmware-failed"] != attempted or ann["kube32.io/firmware-state"] != "Confirmed"):
        raise RuntimeError("The bootloader did not restore the confirmed firmware")
    check_pod()
    record_boot(board, node["name"], boots)
    path = CLAIMS + "/data-recorder-0"
    board.request(path, "DELETE", expected=202)
    meta = board.request(path)["metadata"]
    if meta.get("finalizers") != ["sampling.example.org/archive"]:
        raise RuntimeError(f"PVC protection and external cleanup were not independent: {meta}")
    board.request(path, "PATCH", {"metadata": {"uid": meta["uid"], "finalizers": []}})
    board.request(path, expected=404)
    print("ESP32-S3 rollout, confirmation, rollback and Pod recovery passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emulator", default="esp-emu")
    parser.add_argument("--flash", required=True, type=Path)
    parser.add_argument("--initial", required=True, type=Path)
    parser.add_argument("--upgrade", required=True, type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="kube32-emu-") as tmp:
        config = Path(tmp) / "settings.json"
        config.write_text('{"autoupdate":false}')
        flash = Path(tmp) / "flash.bin"
        flash.write_bytes(args.flash.read_bytes().ljust(8 * 1024 * 1024, b"\xff"))
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        command = [args.emulator, "--config", str(config), "--chip", "esp32s3", "--firmware", str(flash),
                   "--wifi-ssid", "kube32-lab", "--wifi-password", "kube32-emu-lab",
                   "--psram-size", "8M", "--net", "user,net=10.0.2.0/24", "--timeout", "900s",
                   "--console", "uart0", "--uart-tcp", f"127.0.0.1:{port}"]
        with subprocess.Popen(command, stdin=subprocess.DEVNULL) as child:
            try:
                with connect(child, port) as sock, sock.makefile("rb") as reader:
                    exercise(Board(sock, reader), args.initial, args.upgrade)
            finally:
                child.terminate()
                try:
                    child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    child.kill()


if __name__ == "__main__":
    main()
