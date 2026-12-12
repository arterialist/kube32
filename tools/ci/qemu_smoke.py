#!/usr/bin/env python3
"""Run an ESP32-C3 worker against a control-plane-only simulator in an isolated container."""

from __future__ import annotations

import argparse
import contextlib
import http.client
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

API_PORT = 6443
POD_PORT = 27000
DEPLOYMENTS = "/apis/apps/v1/namespaces/default/deployments"
PODS = "/api/v1/namespaces/default/pods"


def request(path, method="GET", body=None, *, pod=None, port=API_PORT):
    if pod:
        port = POD_PORT
    headers = {"X-Kube32-Pod": "default/" + pod} if pod else {}
    if body is not None:
        headers["Content-Type"] = "application/merge-patch+json" if method == "PATCH" else "application/json"
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=6)
    try:
        conn.request(method, path, json.dumps(body) if body is not None else None, headers)
        response = conn.getresponse()
        data = response.read()
        if not 200 <= response.status < 300:
            raise RuntimeError(f"{method} {path} returned {response.status}: {data[:600]!r}")
        return json.loads(data) if data and method != "DELETE" else None
    finally:
        conn.close()


@contextlib.contextmanager
def process(name, command, work):
    log = work / (name + ".log")
    with log.open("wb") as output:
        child = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT, cwd=work)
        try:
            yield child
        except BaseException:
            if name == "esp32c3" and (work / "uart.log").exists():
                uart = (work / "uart.log").read_text(errors="replace")
                print("\n".join(uart.splitlines()[-50:]), file=sys.stderr)
            print(f"Last lines from {name}", file=sys.stderr)
            print("\n".join(log.read_text(errors="replace").splitlines()[-65:]), file=sys.stderr)
            raise
        finally:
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


def firmware_node():
    nodes = request("/api/v1/nodes")["items"]
    if not nodes:
        return None
    info = nodes[0]["status"]["nodeInfo"]
    if len(nodes) != 1 or (info["operatingSystem"], info["architecture"]) != ("freertos", "riscv32"):
        raise RuntimeError(f"Expected just the emulated board, got {len(nodes)} nodes and {info}")
    if ready(nodes[0]):
        annotations = nodes[0]["metadata"]["annotations"]
        if annotations.get("kube32.io/firmware-slot-bytes") != "0" or annotations.get("kube32.io/firmware-chip") != "esp32c3":
            raise RuntimeError("Incorrect single-slot C3 firmware capabilities")
        return nodes[0]["metadata"]["name"]


def exercise(sim, board):
    node = wait_for("the FreeRTOS/riscv32 worker to register Ready", firmware_node, sim, board)
    print("Registered", node, flush=True)
    if any(s["medium"] == "flash" for s in request("/blobs", port=POD_PORT)["stores"]):
        raise RuntimeError("The C3 exposed its running partition as blob storage")
    resources = {"memory": "32Ki"}
    template = {
        "metadata": {"labels": {"app": "probe"}},
        "spec": {
            "nodeSelector": {"kubernetes.io/hostname": node},
            "terminationGracePeriodSeconds": 1,
            "containers": [{"name": "echo", "image": "wasm://embedded/echo:v1",
                            "resources": {"requests": resources, "limits": resources}}],
        },
    }
    request(DEPLOYMENTS, "POST", {
        "apiVersion": "apps/v1", "kind": "Deployment", "metadata": {"name": "probe"},
        "spec": {"replicas": 1, "selector": {"matchLabels": {"app": "probe"}},
                 "strategy": {"type": "Recreate"}, "template": template},
    })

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
            return pod["metadata"]["name"]

    previous = None
    for revision in (1, 2):
        if previous:
            request(DEPLOYMENTS + "/probe", "PATCH", {
                "spec": {"template": {"metadata": {"labels": {"revision": str(revision)}}}},
            })
        name = wait_for(f"pod revision {revision} to become Ready", running, sim, board)
        for count in (1, 2):
            path = f"/probe/{revision}/{count}"
            echo = request(path, pod=name)
            if echo.get("pod") != "echo" or echo.get("requests") != count or path not in echo.get("request", ""):
                raise RuntimeError(f"Bad echo from {name}: {echo}")
            print(name, "served", path, flush=True)
        previous = name

    request(DEPLOYMENTS + "/probe", "DELETE")
    wait_for("the worker to release the last pod", lambda: not request(PODS)["items"], sim, board)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sim", type=Path, default=Path("build-host/kube32-sim"))
    parser.add_argument("--flash", type=Path, default=Path("build-qemu/flash-merged.bin"))
    parser.add_argument("--qemu", default=shutil.which("qemu-system-riscv32"))
    args = parser.parse_args()
    if not args.qemu:
        tools = Path(os.environ.get("IDF_TOOLS_PATH", "~/.espressif")).expanduser()
        matches = sorted(tools.glob("tools/qemu-riscv32/*/qemu/bin/qemu-system-riscv32"))
        if not matches:
            parser.error("Install Espressif qemu-riscv32 or pass --qemu")
        args.qemu = str(matches[-1])

    for port in (API_PORT, POD_PORT):
        with socket.socket() as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(("127.0.0.1", port))

    with tempfile.TemporaryDirectory(prefix="kube32-qemu-") as temp:
        work = Path(temp)
        shutil.copyfile(args.flash, work / "flash.bin")
        control = [str(args.sim.resolve()), "--role", "control-plane", "--node-name", "cp-qemu",
                   "--workers", "", "--port", str(API_PORT), "--data-dir", str(work / "data")]
        # Map the board's default AP gateway to the container's loopback.
        emulator = [args.qemu, "-M", "esp32c3", "-nographic", "-monitor", "none", "-no-reboot", "-serial", "file:uart.log",
                    "-drive", "file=flash.bin,if=mtd,format=raw",
                    "-nic", f"user,model=open_eth,net=192.168.4.0/24,host=192.168.4.1,hostfwd=tcp:127.0.0.1:{POD_PORT}-:7000"]
        with process("control-plane", control, work) as sim:
            wait_for("an empty control plane", lambda: request("/api/v1/nodes")["items"] == [], sim, timeout=15)
            with process("esp32c3", emulator, work) as board:
                exercise(sim, board)
                console = (work / "uart.log").read_text(errors="replace")
                for line in console.splitlines():
                    if "[FIRMWARE]" in line or "[BLOBS]" in line:
                        print(line)
                if any(marker in console for marker in ("Guru Meditation", "panic'ed", "abort() was called", "Rebooting...")):
                    raise RuntimeError("The worker crashed or rebooted during the test")
    print("ESP32-C3 firmware smoke test passed")


if __name__ == "__main__":
    main()
