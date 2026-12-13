"""Issue a worker credential without displaying it or putting it in argv."""
import base64
import contextlib
import hashlib
import json
import os
import re
import subprocess
import time
from urllib.parse import urlsplit

from .common import EXIT_INPUT, EXIT_KUBECTL, EXIT_OK, err_exit
from .console import _certificate, board_status, install_token
from .kube import ApiError, kubectl_base, kubectl_missing
from .ports import PortError, choose_port

CREDENTIALS = "/apis/kube32.io/v1/workercredentials"


def _kubectl(base, args, error, body=None):
    # Don't forward stdout, stderr or the JSON decoder's input on failure.
    # Both kubectl and a serial console can echo an issued credential.
    try:
        result = subprocess.run(base + args, input=json.dumps(body).encode() if body else None,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15)
        if result.returncode == 0:
            obj = json.loads(result.stdout)
            if isinstance(obj, dict):
                return obj
    except (OSError, ValueError, subprocess.TimeoutExpired):
        pass
    raise ApiError(error)


def _cluster(base, server):
    cluster = _kubectl(base, ["config", "view", "--minify", "--flatten", "--raw",
                              "-o", "jsonpath={.clusters[0].cluster}"],
                       "cannot read the selected kubectl context")
    url = urlsplit(server or cluster.get("server", ""))
    if url.scheme != "https" or not url.hostname or cluster.get("insecure-skip-tls-verify"):
        raise ApiError("worker enrollment requires a verified HTTPS kubectl context")
    return cluster


def _check_board(ser, name, cluster):
    fields = board_status(ser)
    if fields.get("role") != "worker" or fields.get("node") != name:
        raise ValueError("connect the worker named %s and check its role and K32_CMD:STATUS" % name)
    if fields.get("api_tls") != "on" or not fields.get("api_ca_pem_sha256"):
        raise ValueError("update the worker firmware and install the API certificate with kube32 console --api-ca")
    # --api-ca writes a canonical PEM. Check that exact public trust anchor
    # before a rotation disables the credential on an existing board.
    pem, _ = _certificate(base64.b64decode(cluster.get("certificate-authority-data", ""), validate=True))
    if fields["api_ca_pem_sha256"] != hashlib.sha256(pem).hexdigest():
        raise ValueError("worker API certificate differs from the selected kubectl context")


def _issue(base, name, rotate):
    path = CREDENTIALS
    meta = {"name": name}
    if rotate:
        path += "/" + name
        old = _kubectl(base, ["get", "--raw", path], "cannot read this worker's current credential metadata")
        meta.update({key: old["metadata"][key] for key in ("uid", "resourceVersion")})
    verb = "replace" if rotate else "create"
    error = ("could not rotate this credential, check administrator access and the current resourceVersion" if rotate else
             "could not enroll worker, check administrator access and kubectl get workercredentials "
             "(use --rotate to replace an existing credential)")
    result = _kubectl(base, [verb, "--raw", path, "-f", "-"], error,
                      {"apiVersion": "kube32.io/v1", "kind": "WorkerCredential", "metadata": meta})
    metadata = result["metadata"]
    token = result["status"]["token"]
    if (metadata["name"] != name or not re.fullmatch(r"k32w1\." + re.escape(name) + r"\.[0-9a-f]{48}", token)
            or not metadata["uid"] or not metadata["resourceVersion"]):
        raise ApiError("unexpected enrollment response, check kubectl get workercredentials")
    return token.encode("ascii"), metadata["uid"] + "/" + metadata["resourceVersion"]


def _wait_ready(base, name, binding):
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        try:
            node = _kubectl(base, ["get", "--raw", "/api/v1/nodes/" + name], "waiting for registration")
            current = node.get("metadata", {}).get("annotations", {}).get("kube32.io/worker-credential")
            ready = any(c.get("type") == "Ready" and c.get("status") == "True"
                        for c in node.get("status", {}).get("conditions", []))
            if current == binding and ready:
                return
        except ApiError:
            pass
        time.sleep(2)
    raise ApiError("credential stored but worker did not report Ready within 90 seconds, check its console and API address")


@contextlib.contextmanager
def _private_file(path):
    # Reserve the destination before asking the API to invalidate a token.
    with open(path, "xb", opener=lambda p, flags: os.open(p, flags, 0o600)) as dest:
        try:
            yield dest
            dest.flush()
            os.fsync(dest.fileno())
        except BaseException:
            with contextlib.suppress(OSError):
                if os.path.samestat(os.fstat(dest.fileno()), os.lstat(path)):
                    os.unlink(path)
            raise


def enroll(args):
    if not re.fullmatch(r"[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?", args.name):
        return err_exit("worker name must be a DNS label of 1 to 63 lowercase letters, digits or hyphens", EXIT_INPUT)
    base = kubectl_base(args)
    missing = kubectl_missing(base)
    if missing:
        return err_exit(missing, EXIT_INPUT)
    issued = False
    try:
        cluster = _cluster(base, args.server)
        if args.output is not None:
            with _private_file(args.output) as dest:
                token, _ = _issue(base, args.name, args.rotate)
                issued = True
                dest.write(token + b"\n")
            print("Saved a private credential for worker %s to %s." % (args.name, args.output))
            return EXIT_OK

        from .gateway import open_serial
        with open_serial(choose_port(args.port)) as ser:
            _check_board(ser, args.name, cluster)
            token, binding = _issue(base, args.name, args.rotate)
            issued = True
            install_token(ser, token)
        print("Worker %s stored its credential and is rebooting." % args.name, flush=True)
        if not args.no_wait:
            _wait_ready(base, args.name, binding)
            print("Worker %s registered with its new credential and is Ready." % args.name)
        return EXIT_OK
    except ApiError as exc:
        return err_exit(str(exc), EXIT_KUBECTL)
    except (KeyError, TypeError, AttributeError):
        return err_exit("unexpected cluster response, check kubectl get workercredentials", EXIT_KUBECTL)
    except (PortError, OSError, ValueError) as exc:
        if issued:
            return err_exit("credential issued but delivery not confirmed, check the worker and retry with --rotate", EXIT_INPUT)
        return err_exit(str(exc), EXIT_INPUT)
