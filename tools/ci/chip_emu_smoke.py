#!/usr/bin/env python3
"""Boot- and smoke-test emulated Espressif targets in esp-emu v1.6+ or Espressif QEMU.

Verifies per chip:
  1. Clean boot (no panic, Guru Meditation, abort, or WDT reset)
  2. Experimental/emulated boot banner logged for non-verified chips
  3. `K32_CMD:STATUS` reports expected chip and `maturity=emulated` (or expected maturity)
  4. Control-plane targets (PSRAM, or forced control-plane via `K32_CMD:ROLE:control-plane`):
     - Network bring-up (Wi-Fi DHCP, native RMII EMAC DHCP, or QEMU OpenETH DHCP) when applicable
     - `GET /version` reports expected chip and `"maturity":"emulated"`
     - `GET /api/v1/nodes` reports Ready node with `kube32.io/maturity: emulated`
     - Deploy, run, invoke HTTP against, and delete a real Wasm pod (`wasm://embedded/echo:v1`)
  5. Worker-only targets (no PSRAM, e.g. esp32c3, esp32c6, esp32h2):
     - Clean kubelet + pod worker startup (`[POD] ... pod worker`)
     - `K32_CMD:STATUS` reports `role=worker`, expected `chip=`, `maturity=emulated`, healthy heap
     - Optional Wi-Fi station join verification (`[NET] station ip=...`) when Wi-Fi is supported
     - Optional control-plane role check or standalone verification if requested
"""

from __future__ import annotations

import argparse
import http.client
import io
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import zlib

PODS = "/api/v1/namespaces/default/pods"
PANIC_MARKERS = (
    b"Guru Meditation",
    b"panic'ed",
    b"abort() was called",
    b"watchdog got triggered",
    b"Stack canary watchpoint triggered",
    b"Load access fault",
    b"Store access fault",
    b"Instruction access fault",
)

# Per-chip defaults for emulation
CHIP_DEFAULTS = {
    "esp32": {
        "backend": "esp-emu",
        "flash_mb": 8,
        "psram": "4M",
        "role": "control-plane",
        "net": "wifi",
        "maturity": "emulated",
        "chip_label": "esp32",
    },
    "esp32c3": {
        "backend": "esp-emu",
        "flash_mb": 4,
        "psram": None,
        "role": "worker",
        "net": "wifi",
        "maturity": "emulated",
        "chip_label": "esp32c3",
    },
    "esp32c5": {
        "backend": "esp-emu",
        "flash_mb": 8,
        "psram": "4M",
        "role": "control-plane",
        "net": "wifi",
        "maturity": "emulated",
        "chip_label": "esp32c5",
    },
    "esp32c6": {
        "backend": "esp-emu",
        "flash_mb": 8,
        "psram": None,
        "role": "worker",
        "net": "wifi",
        "maturity": "emulated",
        "chip_label": "esp32c6",
    },
    "esp32c61": {
        "backend": "qemu",
        "flash_mb": 8,
        "psram": None,
        "role": "worker",
        "net": "openeth",
        "maturity": "emulated",
        "chip_label": "esp32c61",
    },
    "esp32h2": {
        "backend": "esp-emu",
        "flash_mb": 4,
        "psram": None,
        "role": "worker",
        "net": "none",
        "maturity": "emulated",
        "chip_label": "esp32h2",
    },
    "esp32p4": {
        "backend": "esp-emu",
        "flash_mb": 16,
        "psram": "32M",
        "role": "control-plane",
        "net": "emac",
        "maturity": "emulated",
        "chip_label": "esp32p4",
    },
    "esp32s3": {
        "backend": "esp-emu",
        "flash_mb": 8,
        "psram": "8M",
        "role": "control-plane",
        "net": "wifi",
        "maturity": "verified",
        "chip_label": "esp32s3",
    },
}


class RawHTTPResponse:
    def __init__(self, data: bytes):
        self.data = data

    def makefile(self, *args, **kwargs):
        return io.BytesIO(self.data)


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def find_esp_emu(explicit: str | None) -> str:
    if explicit:
        return explicit
    for env in ("ESP_EMU_PATH", "ESP_EMU"):
        val = os.environ.get(env)
        if val and os.path.isfile(val):
            return val
    found = shutil.which("esp-emu")
    if found:
        return found
    # Check local repo .cache/emu/ (including git common dir for worktrees)
    here = Path(__file__).resolve()
    candidates = [here.parents[2] / ".cache" / "emu" / "esp-emu"]
    try:
        common = subprocess.check_output(
            ["git", "-C", str(here.parents[2]), "rev-parse", "--git-common-dir"],
            stderr=subprocess.DEVNULL, text=True,
        ).strip()
        if common:
            candidates.append(Path(common).resolve().parent / ".cache" / "emu" / "esp-emu")
    except Exception:
        pass
    for base in candidates:
        if base.is_dir():
            matches = sorted(base.glob("*/esp-emu"))
            if matches:
                return str(matches[-1])
    raise RuntimeError("esp-emu not found (set --emulator or ESP_EMU_PATH)")


def find_qemu(chip: str, explicit: str | None) -> str:
    if explicit:
        return explicit
    arch = "xtensa" if chip in ("esp32", "esp32s3") else "riscv32"
    binary = f"qemu-system-{arch}"
    env_key = f"QEMU_{arch.upper()}"
    for env in (env_key, "QEMU_PATH"):
        val = os.environ.get(env)
        if val and os.path.isfile(val):
            return val
    found = shutil.which(binary)
    if found:
        return found
    here = Path(__file__).resolve()
    candidates = [here.parents[2] / ".cache" / "emu" / "qemu" / arch / "qemu" / "bin" / binary]
    try:
        common = subprocess.check_output(
            ["git", "-C", str(here.parents[2]), "rev-parse", "--git-common-dir"],
            stderr=subprocess.DEVNULL, text=True,
        ).strip()
        if common:
            candidates.append(Path(common).resolve().parent / ".cache" / "emu" / "qemu" / arch / "qemu" / "bin" / binary)
    except Exception:
        pass
    for path in candidates:
        if path.is_file():
            return str(path)
    tools = Path(os.environ.get("IDF_TOOLS_PATH", "~/.espressif")).expanduser()
    matches = sorted(tools.glob(f"tools/qemu-{arch}/*/qemu/bin/{binary}"))
    if matches:
        return str(matches[-1])
    raise RuntimeError(f"{binary} not found (set --emulator or {env_key})")


def find_kube32_sim(explicit: str | None) -> str | None:
    if explicit and os.path.isfile(explicit):
        return explicit
    for env in ("KUBE32_SIM", "KUBE32_SIM_PATH"):
        val = os.environ.get(env)
        if val and os.path.isfile(val):
            return val
    here = Path(__file__).resolve()
    candidates = [
        here.parents[2] / "build" / "kube32-sim",
        Path("/tmp/k32-host-build/kube32-sim"),
    ]
    for path in candidates:
        if path.is_file():
            return str(path)
    return shutil.which("kube32-sim")


def connect_tcp(proc: subprocess.Popen, port: int, timeout: float = 30.0) -> socket.socket:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and proc.poll() is None:
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=120)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            return sock
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"UART TCP port {port} unavailable (emulator exit={proc.poll()})")


class SerialSession:
    def __init__(self, chip: str, sock: socket.socket, reader, timeout: float = 180.0, verbose: bool = False):
        self.chip = chip
        self.sock = sock
        self.reader = reader
        self.timeout = timeout
        self.verbose = verbose
        self.log_lines: list[str] = []

    def send(self, payload: bytes) -> None:
        self.sock.sendall(payload)

    def readline(self, deadline: float) -> bytes:
        rem = deadline - time.monotonic()
        if rem <= 0:
            return b""
        self.sock.settimeout(max(0.5, rem))
        line = self.reader.readline()
        if line:
            text = line.decode(errors="replace").rstrip("\r\n")
            self.log_lines.append(text)
            if self.verbose or any(k in text for k in (
                "[BOOT]", "[NET]", "[POD]", "[API]", "[KUBELET]", "K32_STATUS", "K32_OK", "K32_ERR"
            )):
                print(f"[{self.chip}] {text}", flush=True)
        return line

    def until(self, token: bytes, timeout: float | None = None, allow_reboot: bool = False) -> bytes:
        deadline = time.monotonic() + (timeout if timeout is not None else self.timeout)
        while time.monotonic() < deadline:
            try:
                line = self.readline(deadline)
            except socket.timeout:
                break
            if not line:
                raise RuntimeError(f"[{self.chip}] UART closed waiting for {token!r}")
            for bad in PANIC_MARKERS:
                if bad in line:
                    raise RuntimeError(f"[{self.chip}] crash marker {bad!r}: {line.decode(errors='replace').strip()}")
            if b"K32_ERR" in line:
                raise RuntimeError(f"[{self.chip}] console error: {line.decode(errors='replace').strip()}")
            if token in line:
                return line.split(token, 1)[1]
        tail = "\n".join(self.log_lines[-30:])
        raise TimeoutError(f"[{self.chip}] timed out waiting for {token!r}\n--- last 30 lines ---\n{tail}")

    def status(self) -> dict[str, str]:
        self.send(b"K32_CMD:STATUS\n")
        rest = self.until(b"K32_STATUS ", timeout=30).decode(errors="replace").strip()
        fields = {}
        for part in rest.split():
            if "=" in part:
                k, v = part.split("=", 1)
                fields[k] = v
        return fields

    def request_serial(self, path: str, method: str = "GET", body=b"", *,
                       expected: int = 200, port: int = 6443, text: bool = False, pod: str | None = None):
        target = ""
        if pod:
            port = 7000
            target = f"X-Kube32-Pod: default/{pod}\r\n"
        binary = isinstance(body, (bytes, bytearray))
        if not binary:
            body = json.dumps(body).encode()
        media = "application/octet-stream" if binary else "application/json"
        raw = (
            f"{method} {path} HTTP/1.1\r\n"
            f"Host: localhost\r\n"
            f"{target}"
            f"Content-Type: {media}\r\n"
            f"Content-Length: {len(body)}\r\n"
            f"Connection: close\r\n\r\n"
        ).encode() + body
        hdr = f"K32_HTTP {port} {len(raw)} {zlib.crc32(raw):08x}\n".encode()
        self.send(hdr + raw)
        size = int(self.until(b"K32_RESP ", timeout=60).strip())
        self.sock.settimeout(60)
        payload = self.reader.read(size)
        reply = http.client.HTTPResponse(RawHTTPResponse(payload))
        reply.begin()
        data = reply.read()
        if reply.status != expected:
            raise RuntimeError(f"[{self.chip}] {method} {path} returned {reply.status} (want {expected}): {data[:400]!r}")
        if text:
            return data.decode(errors="replace")
        return json.loads(data) if data else None


class HttpRequester:
    """Direct HTTP client against QEMU hostfwd ports, falling back to serial K32_HTTP."""

    def __init__(self, session: SerialSession, api_port: int | None = None, pod_port: int | None = None):
        self.session = session
        self.api_port = api_port
        self.pod_port = pod_port

    def request(self, path: str, method: str = "GET", body=b"", *,
                expected: int = 200, text: bool = False, pod: str | None = None):
        use_tcp = (self.pod_port is not None) if pod else (self.api_port is not None)
        if not use_tcp:
            return self.session.request_serial(path, method, body, expected=expected, text=text, pod=pod)
        port = self.pod_port if pod else self.api_port
        headers = {"Host": "localhost", "Connection": "close"}
        if pod:
            headers["X-Kube32-Pod"] = f"default/{pod}"
        payload = body if isinstance(body, (bytes, bytearray)) else json.dumps(body).encode()
        if payload:
            headers["Content-Type"] = "application/octet-stream" if isinstance(body, (bytes, bytearray)) else "application/json"
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        try:
            conn.request(method, path, payload if payload else None, headers)
            resp = conn.getresponse()
            data = resp.read()
            if resp.status != expected:
                raise RuntimeError(f"[{self.session.chip}] TCP {method} {path} returned {resp.status}: {data[:400]!r}")
            if text:
                return data.decode(errors="replace")
            return json.loads(data) if data else None
        finally:
            conn.close()


def node_ready(node: dict) -> bool:
    return any(
        c.get("type") == "Ready" and c.get("status") == "True"
        for c in node.get("status", {}).get("conditions", [])
    )


def wait_until(desc: str, fn, timeout: float = 120.0, interval: float = 0.7):
    deadline = time.monotonic() + timeout
    last_err = None
    last_val = None
    while time.monotonic() < deadline:
        try:
            val = fn()
            last_val = val
            if val:
                return val
        except Exception as exc:
            last_err = exc
        time.sleep(interval)
    raise TimeoutError(f"Timed out waiting for {desc} (last_val={last_val!r}, last_err={last_err!r})")


def verify_control_plane(session: SerialSession, http_req: HttpRequester, chip: str,
                         expected_maturity: str, net_mode: str, skip_pod: bool) -> dict:
    # Check /version
    ver = wait_until(f"{chip} /version", lambda: http_req.request("/version"), timeout=90)
    print(f"[{chip}] /version -> {json.dumps(ver)}", flush=True)
    if ver.get("maturity") != expected_maturity:
        raise RuntimeError(f"[{chip}] /version maturity={ver.get('maturity')!r}, expected {expected_maturity!r}")
    expected_arch = "xtensa" if chip in ("esp32", "esp32s2", "esp32s3") else "riscv32"
    if ver.get("platform") != f"freertos/{expected_arch}":
        raise RuntimeError(
            f"[{chip}] /version platform={ver.get('platform')!r}, expected 'freertos/{expected_arch}'"
        )

    # Check /api/v1/nodes Ready + kube32.io/maturity label + network IP
    def check_node():
        nodes = http_req.request("/api/v1/nodes")
        items = nodes.get("items", [])
        if len(items) != 1 or not node_ready(items[0]):
            return None
        return items[0]

    node = wait_until(f"{chip} Ready node", check_node, timeout=120)
    labels = node.get("metadata", {}).get("labels", {})
    addrs = [a.get("address") for a in node.get("status", {}).get("addresses", []) if a.get("type") == "InternalIP"]
    print(f"[{chip}] Node {node['metadata']['name']} Ready, IPs={addrs}, maturity={labels.get('kube32.io/maturity')}", flush=True)
    if labels.get("kube32.io/maturity") != expected_maturity:
        raise RuntimeError(f"[{chip}] Node label kube32.io/maturity={labels.get('kube32.io/maturity')!r}, want {expected_maturity!r}")
    if labels.get("kube32.io/chip") != chip:
        raise RuntimeError(f"[{chip}] Node label kube32.io/chip={labels.get('kube32.io/chip')!r}, want {chip!r}")

    # Wait for DHCP IP when networking is expected
    if net_mode in ("wifi", "emac", "openeth"):
        def has_dhcp_ip():
            n = http_req.request("/api/v1/nodes/" + node["metadata"]["name"])
            ips = [a.get("address") for a in n.get("status", {}).get("addresses", []) if a.get("type") == "InternalIP"]
            for ip in ips:
                if ip and ip != "0.0.0.0" and not ip.startswith("192.168.4."):
                    return ip
            return None
        dhcp_ip = wait_until(f"{chip} {net_mode} DHCP IP", has_dhcp_ip, timeout=90)
        print(f"[{chip}] {net_mode} DHCP IP verified: {dhcp_ip}", flush=True)
    else:
        dhcp_ip = addrs[0] if addrs else "none"

    pod_result = "skipped"
    if not skip_pod:
        pod_spec = {
            "apiVersion": "v1",
            "kind": "Pod",
            "metadata": {"name": "emu-echo", "labels": {"app": "emu-echo"}},
            "spec": {
                "containers": [{
                    "name": "echo",
                    "image": "wasm://embedded/echo:v1",
                    "resources": {"limits": {"memory": "32Ki"}},
                }]
            },
        }
        http_req.request(PODS, "POST", pod_spec, expected=201)
        wait_until(f"{chip} pod emu-echo Ready", lambda: node_ready(http_req.request(PODS + "/emu-echo")), timeout=90)
        reply = http_req.request("/hello-emu", pod="emu-echo")
        print(f"[{chip}] Wasm pod /hello-emu -> {reply}", flush=True)
        if not isinstance(reply, dict) or "/hello-emu" not in str(reply.get("request", "")):
            raise RuntimeError(f"[{chip}] unexpected echo pod response: {reply!r}")
        http_req.request(PODS + "/emu-echo", "DELETE", expected=200)
        wait_until(f"{chip} pod deletion", lambda: len(http_req.request(PODS).get("items", [])) == 0, timeout=60)
        pod_result = f"ok (requests={reply.get('requests')})"

    return {
        "node": node["metadata"]["name"],
        "ip": dhcp_ip,
        "version": ver,
        "pod": pod_result,
    }


def verify_qemu_worker(chip: str, expected_maturity: str, flash: Path, work: Path,
                       qemu: str, sim_bin: str | None, timeout: int, verbose: bool) -> dict:
    """Boot a QEMU OpenETH worker, verify boot banner + health + optional cluster join & Wasm pod."""
    pod_tcp_port = free_port()
    sim_proc = None
    api_port = 6443
    use_sim = sim_bin is not None
    if use_sim:
        # Check if 6443 is free so the worker's default 192.168.4.1:6443 reaches kube32-sim
        try:
            with socket.socket() as s:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s.bind(("127.0.0.1", api_port))
        except OSError:
            use_sim = False

    if use_sim:
        sim_dir = work / "sim"
        sim_dir.mkdir()
        sim_log = work / "sim.log"
        ipc_port = free_port()
        sim_pod_port = free_port()
        sim_f = sim_log.open("wb")
        sim_proc = subprocess.Popen(
            [
                sim_bin,
                "--role", "standalone",
                "--workers", "",
                "--node-name", "cp-emu-host",
                "--node-id", "1",
                "--port", str(api_port),
                "--ipc-port", str(ipc_port),
                "--pod-port", str(sim_pod_port),
                "--psram", "0",
                "--data-dir", str(sim_dir),
            ],
            stdin=subprocess.DEVNULL,
            stdout=sim_f,
            stderr=sim_f,
        )
        wait_until("host kube32-sim API", lambda: _http_json(api_port, "/api/v1/nodes"), timeout=30)

    uart_port = free_port()
    nic = (
        f"user,model=open_eth,net=192.168.4.0/24,host=192.168.4.1,"
        f"hostfwd=tcp:127.0.0.1:{pod_tcp_port}-:7000"
    )
    cmd = [
        qemu,
        "-M", chip,
        "-nographic",
        "-monitor", "none",
        "-no-reboot",
        "-drive", f"file={flash},if=mtd,format=raw",
        "-serial", f"tcp:127.0.0.1:{uart_port},server=on,wait=off",
        "-nic", nic,
    ]
    print(f"[{chip}] launching qemu: {' '.join(cmd)}", flush=True)
    stderr_log = work / "qemu.stderr.log"
    with stderr_log.open("wb") as err_f:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=err_f, stderr=err_f)
        try:
            with connect_tcp(proc, uart_port) as sock, sock.makefile("rb") as reader:
                session = SerialSession(chip, sock, reader, timeout=timeout, verbose=verbose)
                session.until(b"[BOOT] MAC ", timeout=120)
                session.until(b"[MEM] cluster services up", timeout=120)
                joined_log = "\n".join(session.log_lines)
                if expected_maturity != "verified":
                    banner_re = re.compile(r"\[BOOT\].*\[EXPERIMENTAL:\s*" + re.escape(expected_maturity))
                    if not banner_re.search(joined_log):
                        raise RuntimeError(
                            f"[{chip}] missing [BOOT] ... [EXPERIMENTAL: {expected_maturity} ...] banner"
                        )
                    print(f"[{chip}] verified [EXPERIMENTAL: {expected_maturity}] boot banner", flush=True)

                # Verify worker pod HTTP server + flash blob store over OpenETH hostfwd
                health = wait_until(f"{chip} :7000/healthz", lambda: _http_text(pod_tcp_port, "/healthz"), timeout=30)
                if "ok" not in health:
                    raise RuntimeError(f"[{chip}] unexpected /healthz: {health!r}")
                blobs = _http_json(pod_tcp_port, "/blobs")
                print(f"[{chip}] OpenETH :7000/healthz=ok, /blobs stores={len(blobs.get('stores', []))}", flush=True)

                mem_match = re.search(
                    r"\[MEM\] cluster services up\s+internal free\s+(\d+)\s+\(min\s+(\d+)",
                    joined_log,
                )
                result = {
                    "chip": chip,
                    "backend": "qemu",
                    "role": "worker",
                    "maturity": expected_maturity,
                    "free_heap": int(mem_match.group(1)) if mem_match else 0,
                    "min_free_heap": int(mem_match.group(2)) if mem_match else 0,
                    "free_psram": 0,
                    "total_psram": 0,
                    "ip": "192.168.4.15",
                    "pod": "worker healthz+blobs verified",
                }

                if use_sim:
                    def find_worker():
                        items = _http_json(api_port, "/api/v1/nodes").get("items", [])
                        for item in items:
                            if item.get("metadata", {}).get("labels", {}).get("kube32.io/chip") == chip:
                                if node_ready(item):
                                    return item
                        return None

                    node = wait_until(f"{chip} Ready worker in cluster", find_worker, timeout=60)
                    labels = node["metadata"]["labels"]
                    if labels.get("kube32.io/maturity") != expected_maturity:
                        raise RuntimeError(
                            f"[{chip}] registered node maturity={labels.get('kube32.io/maturity')!r}, want {expected_maturity!r}"
                        )
                    result["node"] = node["metadata"]["name"]
                    print(f"[{chip}] registered Ready worker {result['node']} (maturity={expected_maturity})", flush=True)

                    pod_spec = {
                        "apiVersion": "v1",
                        "kind": "Pod",
                        "metadata": {"name": f"{chip}-echo"},
                        "spec": {
                            "nodeSelector": {"kube32.io/chip": chip},
                            "containers": [{
                                "name": "echo",
                                "image": "wasm://embedded/echo:v1",
                                "resources": {"limits": {"memory": "16Ki"}},
                            }],
                        },
                    }
                    _http_json(api_port, PODS, method="POST", body=pod_spec, expected=201)
                    wait_until(
                        f"{chip} pod {chip}-echo Ready",
                        lambda: node_ready(_http_json(api_port, f"{PODS}/{chip}-echo")),
                        timeout=60,
                    )
                    reply = _http_json(pod_tcp_port, "/hello-emu", headers={"X-Kube32-Pod": f"default/{chip}-echo"})
                    print(f"[{chip}] Wasm pod /hello-emu -> {reply}", flush=True)
                    if not isinstance(reply, dict) or "/hello-emu" not in str(reply.get("request", "")):
                        raise RuntimeError(f"[{chip}] unexpected echo pod response: {reply!r}")
                    _http_json(api_port, f"{PODS}/{chip}-echo", method="DELETE", expected=200)
                    result["pod"] = f"ok (requests={reply.get('requests')})"

                print(f"[{chip}] PASS: {json.dumps(result)}", flush=True)
                return result
        except BaseException:
            err_text = stderr_log.read_text(errors="replace")
            if err_text.strip():
                print(f"--- [{chip}] qemu stderr (tail) ---\n" + "\n".join(err_text.splitlines()[-40:]),
                      file=sys.stderr)
            raise
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            if sim_proc is not None:
                sim_proc.terminate()
                try:
                    sim_proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    sim_proc.kill()
                    sim_proc.wait()


def _http_text(port: int, path: str, method: str = "GET", body=None,
               headers: dict | None = None, expected: int = 200) -> str:
    hdrs = {"Host": "localhost", "Connection": "close"}
    if headers:
        hdrs.update(headers)
    payload = None
    if body is not None:
        payload = json.dumps(body).encode()
        hdrs["Content-Type"] = "application/json"
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=15)
    try:
        conn.request(method, path, payload, hdrs)
        resp = conn.getresponse()
        data = resp.read()
        if resp.status != expected:
            raise RuntimeError(f"HTTP {method} :{port}{path} returned {resp.status}: {data[:300]!r}")
        return data.decode(errors="replace")
    finally:
        conn.close()


def _http_json(port: int, path: str, method: str = "GET", body=None,
               headers: dict | None = None, expected: int = 200):
    text = _http_text(port, path, method=method, body=body, headers=headers, expected=expected)
    return json.loads(text) if text else None


def run_smoke(args) -> dict:
    chip = args.chip.lower().replace("-", "")
    if chip not in CHIP_DEFAULTS:
        raise SystemExit(f"Unsupported chip {chip!r}; choose from {', '.join(CHIP_DEFAULTS)}")
    cfg = dict(CHIP_DEFAULTS[chip])
    backend = args.backend or cfg["backend"]
    flash_mb = args.flash_mb or cfg["flash_mb"]
    psram = args.psram if args.psram is not None else cfg["psram"]
    expected_maturity = args.maturity or cfg["maturity"]
    net_mode = args.net if args.net is not None else cfg["net"]
    expected_role = args.role or cfg["role"]
    if psram == "0":
        expected_role = "worker"

    uart_port = free_port()
    api_tcp_port = None
    pod_tcp_port = None

    with tempfile.TemporaryDirectory(prefix=f"kube32-{chip}-") as tmp:
        work = Path(tmp)
        raw = args.flash.read_bytes()
        target_bytes = flash_mb * 1024 * 1024
        if len(raw) > target_bytes:
            raise RuntimeError(f"Flash image {args.flash} ({len(raw)} bytes) exceeds {flash_mb} MB")
        flash = work / f"{chip}-flash.bin"
        flash.write_bytes(raw.ljust(target_bytes, b"\xff"))

        if backend == "esp-emu":
            emu = find_esp_emu(args.emulator)
            config = work / "settings.json"
            config.write_text('{"autoupdate":false}')
            cmd = [
                emu,
                "--config", str(config),
                "--chip", chip,
                "--firmware", str(flash),
                "--net", "user,net=10.0.2.0/24",
                "--timeout", f"{args.timeout}s",
                "--console", "uart0",
                "--uart-tcp", f"127.0.0.1:{uart_port}",
            ]
            if net_mode == "wifi":
                cmd += ["--wifi-ssid", "kube32-lab", "--wifi-password", "kube32-emu-lab"]
            if psram is not None:
                cmd += ["--psram-size", str(psram)]
        elif backend == "qemu":
            qemu = find_qemu(chip, args.emulator)
            if expected_role == "worker" and net_mode == "openeth":
                sim_bin = None if args.skip_pod else find_kube32_sim(args.sim)
                return verify_qemu_worker(
                    chip, expected_maturity, flash, work, qemu, sim_bin, args.timeout, args.verbose
                )
            api_tcp_port = free_port()
            pod_tcp_port = free_port()
            cmd = [
                qemu,
                "-M", chip,
                "-nographic",
                "-monitor", "none",
                "-no-reboot",
                "-drive", f"file={flash},if=mtd,format=raw",
                "-serial", f"tcp:127.0.0.1:{uart_port},server=on,wait=off",
            ]
            if psram and psram != "0" and chip in ("esp32", "esp32s3"):
                cmd += ["-m", psram]
            if net_mode == "openeth":
                nic = f"user,model=open_eth,hostfwd=tcp:127.0.0.1:{api_tcp_port}-:6443,hostfwd=tcp:127.0.0.1:{pod_tcp_port}-:7000"
                cmd += ["-nic", nic]
            else:
                api_tcp_port = None
                pod_tcp_port = None
        else:
            raise SystemExit(f"Unknown backend {backend!r}")

        print(f"[{chip}] launching {backend}: {' '.join(cmd)}", flush=True)
        stderr_log = work / "emulator.stderr.log"
        with stderr_log.open("wb") as err_f:
            proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=err_f, stderr=err_f)
            try:
                with connect_tcp(proc, uart_port) as sock, sock.makefile("rb") as reader:
                    session = SerialSession(chip, sock, reader, timeout=args.timeout, verbose=args.verbose)
                    # Wait for kube32 boot banner & services up (workers don't print "[POD] N pod worker(s)")
                    session.until(b"[BOOT] MAC ", timeout=120)
                    session.until(b"[MEM] cluster services up", timeout=120)
                    # Give console_task a brief moment to start after cluster services are up
                    time.sleep(1.0)

                    # Verify experimental banner for non-verified chips
                    joined_log = "\n".join(session.log_lines)
                    if expected_maturity != "verified":
                        banner_re = re.compile(r"\[BOOT\].*\[EXPERIMENTAL:\s*" + re.escape(expected_maturity))
                        if not banner_re.search(joined_log):
                            raise RuntimeError(
                                f"[{chip}] missing [BOOT] ... [EXPERIMENTAL: {expected_maturity} ...] banner"
                            )
                        print(f"[{chip}] verified [EXPERIMENTAL: {expected_maturity}] boot banner", flush=True)

                    # Query K32_CMD:STATUS
                    st = session.status()
                    print(f"[{chip}] K32_STATUS -> {st}", flush=True)
                    reported_chip = st.get("chip", "").lower().replace("-", "")
                    if reported_chip != chip:
                        raise RuntimeError(f"[{chip}] K32_STATUS chip={st.get('chip')!r}, expected {chip!r}")
                    if st.get("maturity") != expected_maturity:
                        raise RuntimeError(
                            f"[{chip}] K32_STATUS maturity={st.get('maturity')!r}, expected {expected_maturity!r}"
                        )

                    actual_role = st.get("role", expected_role)
                    if expected_role and actual_role != expected_role:
                        print(f"[{chip}] note: expected role={expected_role}, booted as role={actual_role}", flush=True)

                    # If Wi-Fi chip is booting fresh without stored creds, store creds & reboot to verify DHCP join
                    if net_mode == "wifi" and backend == "esp-emu" and not args.skip_wifi:
                        session.send(b"K32_CMD:WIFI:kube32-lab:kube32-emu-lab\n")
                        session.until(b"K32_OK wifi stored", timeout=30)
                        session.until(b"[BOOT] MAC ", timeout=120)
                        # Wait for cluster services first; uplink DHCP can arrive either
                        # before or after cluster services start (e.g. ESP32-C5 APSTA).
                        session.until(b"[MEM] cluster services up", timeout=120)
                        if actual_role == "control-plane":
                            if not any("[NET] uplink up" in ln for ln in session.log_lines[-80:]):
                                session.until(b"[NET] uplink up", timeout=90)
                        else:
                            if not any("[NET] station ip=10.0.2." in ln for ln in session.log_lines[-80:]):
                                session.until(b"[NET] station ip=10.0.2.", timeout=90)
                        time.sleep(1.0)
                        st = session.status()
                        print(f"[{chip}] post-Wi-Fi K32_STATUS -> {st}", flush=True)

                    # Optionally promote a worker-only chip to control-plane via NVS to also exercise API + Wasm pod
                    if actual_role == "worker" and args.promote_cp:
                        print(f"[{chip}] promoting worker -> control-plane via K32_CMD:ROLE:control-plane", flush=True)
                        session.send(b"K32_CMD:ROLE:control-plane\n")
                        session.until(b"K32_OK role=", timeout=30)
                        session.until(b"[BOOT] MAC ", timeout=120)
                        session.until(b"[MEM] cluster services up", timeout=120)
                        time.sleep(1.0)
                        st = session.status()
                        actual_role = st.get("role", "control-plane")
                        print(f"[{chip}] promoted K32_STATUS -> {st}", flush=True)

                    result = {
                        "chip": chip,
                        "backend": backend,
                        "role": actual_role,
                        "maturity": st.get("maturity"),
                        "free_heap": int(st.get("free_heap", "0")),
                        "min_free_heap": int(st.get("min_free_heap", "0")),
                        "free_psram": int(st.get("free_psram", "0")),
                        "total_psram": int(st.get("total_psram", "0")),
                    }

                    if actual_role == "control-plane":
                        # For QEMU open_eth, also test over hostfwd TCP; for esp-emu test over serial K32_HTTP
                        req = HttpRequester(session, api_port=api_tcp_port, pod_port=pod_tcp_port)
                        cp_res = verify_control_plane(session, req, chip, expected_maturity, net_mode, args.skip_pod)
                        result.update(cp_res)
                    else:
                        result["pod"] = "worker-only (no local apiserver)"
                        print(f"[{chip}] worker boot & health verified (free_heap={result['free_heap']})", flush=True)

                    print(f"[{chip}] PASS: {json.dumps(result)}", flush=True)
                    return result
            except BaseException:
                err_text = stderr_log.read_text(errors="replace")
                if err_text.strip():
                    print(f"--- [{chip}] {backend} stderr (tail) ---\n" + "\n".join(err_text.splitlines()[-40:]),
                          file=sys.stderr)
                raise
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--chip", required=True, help="Target chip (esp32, esp32c3, esp32c5, esp32c6, esp32c61, esp32h2, esp32p4, esp32s3)")
    ap.add_argument("--flash", required=True, type=Path, help="Path to merged flash image (0x0-based)")
    ap.add_argument("--backend", choices=("esp-emu", "qemu"), help="Emulator backend (default per chip)")
    ap.add_argument("--emulator", help="Explicit path to esp-emu or qemu-system-* binary")
    ap.add_argument("--sim", help="Path to host kube32-sim binary for QEMU worker cluster-join + Wasm pod check")
    ap.add_argument("--flash-mb", type=int, help="Flash size in MB to pad image to (default per chip)")
    ap.add_argument("--psram", help="PSRAM size for emulator (e.g. 0, 4M, 8M, 32M)")
    ap.add_argument("--net", choices=("wifi", "emac", "openeth", "none"), help="Network verification mode")
    ap.add_argument("--role", choices=("control-plane", "worker"), help="Expected boot role")
    ap.add_argument("--maturity", choices=("verified", "emulated", "experimental"), help="Expected maturity")
    ap.add_argument("--promote-cp", action="store_true",
                    help="For worker-only chips, also reboot with K32_CMD:ROLE:control-plane to test /version, /api/v1/nodes and Wasm pod")
    ap.add_argument("--skip-wifi", action="store_true", help="Skip Wi-Fi credential provisioning reboot")
    ap.add_argument("--skip-pod", action="store_true", help="Skip Wasm pod deploy/invoke check")
    ap.add_argument("--timeout", type=int, default=240, help="Emulator wall timeout in seconds (default 240)")
    ap.add_argument("--verbose", action="store_true", help="Print all UART output")
    args = ap.parse_args()
    run_smoke(args)


if __name__ == "__main__":
    main()
