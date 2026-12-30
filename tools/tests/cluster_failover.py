"""Exercise the actual simulator, worker bridge and quorum backend on loopback."""

import http.client
import shutil
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import time
import urllib.request
import urllib.error

binary = sys.argv[1] if len(sys.argv) > 1 else "build/kube32-sim"
base = 20000 + secrets.randbelow(20000)
count = int(os.getenv("VOTERS", "3"))
worker = count + 1
roster = "udp," + ",".join(f"127.0.0.1:{base + i}" for i in range(1, worker + 1))
key, vote = secrets.token_hex(32), secrets.token_hex(32)
processes = {}
root = Path(tempfile.mkdtemp(prefix="k32-vote-"))
print(root, flush=True)


def start(i):
    directory = root / str(i)
    directory.mkdir(exist_ok=True)
    env = dict(
        os.environ,
        K32_LINK=f"{i},{count},{roster}",
        K32_LINK_KEY=key,
        K32_PROXY_PORT=str(base + 100),
    )
    if i != worker:
        env["K32_VOTE_KEY"] = vote
    with (root / f"{i}.log").open("ab") as log:
        processes[i] = subprocess.Popen(
            [
                binary,
                "--role",
                "worker" if i == worker else "control-plane",
                "--port",
                str(base + 50 + i),
                "--data-dir",
                str(directory),
                "--pod-port",
                "0",
                "--node-name",
                f"test-{i}",
                "--kubelet-name",
                f"test-{i}",
                "--ipc-port",
                str(base + 120 + i),
            ],
            env=env,
            stdout=log,
            stderr=log,
        )


def request(i, path="/readyz", obj=None, method=None):
    port = base + 100 if i == worker else base + 50 + i
    req = urllib.request.Request(
        f"http://127.0.0.1:{port}" + path,
        data=json.dumps(obj).encode() if obj is not None else None,
        headers={"Content-Type": "application/json"},
        method=method,
    )
    with urllib.request.urlopen(req, timeout=3) as r:
        return r.read()


def wait(fn, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        try:
            value = fn()
            if value:
                return value
        except (OSError, ValueError, http.client.HTTPException):
            pass
        time.sleep(0.15)
    raise RuntimeError("timed out: " + str({i: p.poll() for i, p in processes.items()}))


def ready():
    active = []
    for i in range(1, worker):
        try:
            if request(i):
                active.append(i)
        except OSError:
            pass
    assert len(active) <= 1, active
    return active and active[0]


def kill(i):
    processes[i].kill()
    processes[i].wait()


try:
    for i in range(1, worker + 1):
        start(i)
    first = wait(ready)
    print("first leader", first, flush=True)
    path = "/api/v1/namespaces/default/configmaps"

    def put(name):
        return json.loads(
            request(
                worker,
                path,
                {
                    "kind": "ConfigMap",
                    "apiVersion": "v1",
                    "metadata": {"name": name},
                    "data": {"key": "text" * 512},
                },
            )
        )

    saved = put("durable")
    wait(
        lambda: any(
            n["metadata"]["name"] == f"test-{worker}"
            for n in json.loads(request(worker, "/api/v1/nodes"))["items"]
        )
    )
    print("worker registered", flush=True)
    if count > 1:
        kill(first)
        second = wait(ready)
        assert first != second
        print("replacement", second, flush=True)
        wait(lambda: json.loads(request(worker, path + "/durable")) == saved)
        request(worker, path + "/durable", method="DELETE")
        start(first)
        time.sleep(2)
        kill(second)
        third = wait(ready)
        assert third != second
        assert not any(
            x["metadata"]["name"] == "durable"
            for x in json.loads(request(worker, path))["items"]
        )
        print("delete survived, leader", third, flush=True)
        for i in range(1, worker):
            if i != third:
                kill(i)
        try:
            put("minority")
        except (OSError, urllib.error.HTTPError, http.client.HTTPException):
            pass
        else:
            raise AssertionError("minority accepted a write")
        wait(lambda: processes[third].poll() == 75)
        print("minority fenced", flush=True)
finally:
    for i in processes:
        kill(i)
    if sys.exc_info()[0] is None:
        shutil.rmtree(root)
