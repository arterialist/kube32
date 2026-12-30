"""Exercise kube32-sim, dynamic worker links, reverse NodeProxy, TLS failover, and in-process quorum recovery."""

import http.client
import json
import os
from pathlib import Path
import secrets
import shutil
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

binary = sys.argv[1] if len(sys.argv) > 1 else "build/kube32-sim"
base = 20000 + secrets.randbelow(20000)
count = int(os.getenv("VOTERS", "3"))
use_tls = os.getenv("USE_TLS", "1") == "1"

# Voter roster lists ONLY the voting control planes; workers join dynamically!
voter_eps = ",".join(f"127.0.0.1:{base + i}" for i in range(1, count + 1))
voter_roster = f"udp,{voter_eps}"
key, vote = secrets.token_hex(32), secrets.token_hex(32)
processes = {}
root = Path(tempfile.mkdtemp(prefix="k32-vote-"))
print(root, flush=True)

ssl_ctx = ssl._create_unverified_context()


def start_voter(i):
    directory = root / f"v{i}"
    directory.mkdir(exist_ok=True)
    env = dict(
        os.environ,
        K32_LINK=f"{i},{count},{voter_roster}",
        K32_LINK_KEY=key,
    )
    if count > 1:
        env["K32_VOTE_KEY"] = vote
    args = [
        binary,
        "--role",
        "control-plane",
        "--port",
        str(base + 50 + i),
        "--data-dir",
        str(directory),
        "--pod-port",
        "0",
        "--node-name",
        f"voter-{i}",
        "--kubelet-name",
        f"voter-{i}",
        "--ipc-port",
        str(base + 120 + i),
    ]
    if use_tls:
        args.append("--tls")
    with (root / f"v{i}.log").open("ab") as log:
        processes[f"v{i}"] = subprocess.Popen(args, env=env, stdout=log, stderr=log)


def start_dynamic_worker(w_idx):
    directory = root / f"w{w_idx}"
    directory.mkdir(exist_ok=True)
    proxy_port = base + 100 + w_idx
    env = dict(
        os.environ,
        K32_LINK=f"worker,{voter_roster}",
        K32_LINK_KEY=key,
        K32_PROXY_PORT=str(proxy_port),
    )
    args = [
        binary,
        "--role",
        "worker",
        "--data-dir",
        str(directory),
        "--pod-port",
        "0",
        "--node-name",
        f"dyn-worker-{w_idx}",
        "--kubelet-name",
        f"dyn-worker-{w_idx}",
        "--ipc-port",
        str(base + 160 + w_idx),
    ]
    with (root / f"w{w_idx}.log").open("ab") as log:
        processes[f"w{w_idx}"] = subprocess.Popen(args, env=env, stdout=log, stderr=log)


def request_port(port, path="/readyz", obj=None, method=None, https=False):
    scheme = "https" if https else "http"
    req = urllib.request.Request(
        f"{scheme}://127.0.0.1:{port}{path}",
        data=json.dumps(obj).encode() if obj is not None else None,
        headers={"Content-Type": "application/json"},
        method=method,
    )
    kwargs = {"timeout": 3}
    if https:
        kwargs["context"] = ssl_ctx
    with urllib.request.urlopen(req, **kwargs) as r:
        return r.read()


def request_voter(i, path="/readyz", obj=None, method=None, https=False):
    return request_port(base + 50 + i, path, obj, method, https=https)


def request_worker(w_idx, path="/readyz", obj=None, method=None, https=False):
    return request_port(base + 100 + w_idx, path, obj, method, https=https)


def server_cert_der(port):
    with ssl.create_connection(("127.0.0.1", port), timeout=3) as tcp:
        with ssl_ctx.wrap_socket(tcp, server_hostname="kube32-apiserver") as tls_sock:
            return tls_sock.getpeercert(binary_form=True)


def wait(fn, timeout=25):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            value = fn()
            if value:
                return value
        except (OSError, ValueError, http.client.HTTPException):
            pass
        time.sleep(0.15)
    status = {k: p.poll() for k, p in processes.items()}
    raise RuntimeError(f"timed out: {status}")


def ready():
    active = []
    for i in range(1, count + 1):
        try:
            if request_voter(i):
                active.append(i)
        except OSError:
            pass
    assert len(active) <= 1, f"multiple active leaders: {active}"
    return active[0] if active else None


def kill_proc(tag):
    p = processes.get(tag)
    if p and p.poll() is None:
        p.kill()
        p.wait()


try:
    for i in range(1, count + 1):
        start_voter(i)
    start_dynamic_worker(1)

    first = wait(ready)
    print("first leader", first, flush=True)

    first_cert = server_cert_der(base + 50 + first) if use_tls else None
    if use_tls:
        # HTTPS through the dynamic worker's binary proxy must carry the exact same TLS cert!
        assert server_cert_der(base + 101) == first_cert

    cm_path = "/api/v1/namespaces/default/configmaps"

    def put_cm(name, w_idx=1):
        return json.loads(
            request_worker(
                w_idx,
                cm_path,
                {
                    "kind": "ConfigMap",
                    "apiVersion": "v1",
                    "metadata": {"name": name},
                    "data": {"key": "text" * 512},
                },
                https=use_tls,
            )
        )

    saved = put_cm("durable")
    wait(
        lambda: any(
            n["metadata"]["name"] == "dyn-worker-1"
            for n in json.loads(request_worker(1, "/api/v1/nodes", https=use_tls))["items"]
        )
    )
    print("dynamic worker 1 registered", flush=True)

    # Verify reverse NodeProxy stream from leader -> dynamic worker over binary datagrams!
    blobs_resp = wait(
        lambda: json.loads(
            request_voter(first, "/api/v1/nodes/dyn-worker-1/proxy/blobs", https=use_tls)
        )
    )
    assert isinstance(blobs_resp, dict), blobs_resp
    print("reverse NodeProxy tunnel verified", flush=True)

    # Dynamically add a second worker with zero voter reconfiguration!
    start_dynamic_worker(2)
    wait(
        lambda: any(
            n["metadata"]["name"] == "dyn-worker-2"
            for n in json.loads(request_worker(2, "/api/v1/nodes", https=use_tls))["items"]
        )
    )
    print("dynamic worker 2 joined seamlessly", flush=True)

    if count > 1:
        kill_proc(f"v{first}")
        second = wait(ready)
        assert first != second
        print("replacement leader", second, flush=True)

        if use_tls:
            # Shared voter-sealed TLS certificate must stay identical across leader failover!
            assert server_cert_der(base + 50 + second) == first_cert
            assert server_cert_der(base + 101) == first_cert
            print("shared cluster TLS identity survived failover", flush=True)

        wait(lambda: json.loads(request_worker(1, cm_path + "/durable", https=use_tls)) == saved)
        request_worker(1, cm_path + "/durable", method="DELETE", https=use_tls)

        start_voter(first)
        time.sleep(1.5)
        kill_proc(f"v{second}")
        third = wait(ready)
        assert third != second
        assert not any(
            x["metadata"]["name"] == "durable"
            for x in json.loads(request_worker(2, cm_path, https=use_tls))["items"]
        )
        print("delete survived, leader", third, flush=True)

        # Remove majority: remaining minority voter must step down in-process
        # (withdrawing /readyz and refusing writes WITHOUT crashing its process!)
        for i in range(1, count + 1):
            if i != third:
                kill_proc(f"v{i}")

        wait(lambda: ready() is None, timeout=10)
        assert processes[f"v{third}"].poll() is None, "minority voter crashed instead of stepping down cleanly"
        try:
            put_cm("minority")
        except (OSError, urllib.error.HTTPError, http.client.HTTPException):
            pass
        else:
            raise AssertionError("minority accepted a write")
        print("minority stepped down cleanly in-process", flush=True)

        # Heal the quorum by restarting one peer -> cluster automatically recovers!
        peer_to_revive = 1 if third != 1 else 2
        start_voter(peer_to_revive)
        if count >= 5:
            for i in range(1, count + 1):
                if i != third and i != peer_to_revive and len([k for k in range(1, count + 1) if processes[f"v{k}"].poll() is None]) <= count // 2:
                    start_voter(i)
        recovered = wait(ready)
        recovered_cm = put_cm("post-heal")
        assert recovered_cm["metadata"]["name"] == "post-heal"
        print("quorum automatically healed with leader", recovered, flush=True)
finally:
    for tag in list(processes):
        kill_proc(tag)
    if sys.exc_info()[0] is None:
        shutil.rmtree(root)
