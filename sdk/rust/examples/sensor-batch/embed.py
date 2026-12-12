"""Keep both runnable batch examples in sync with the release build."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail on drift without updating the example")
    args = parser.parse_args()
    sdk = Path(__file__).resolve().parents[2]
    target = Path(os.getenv("CARGO_TARGET_DIR", sdk / "target"))
    wasm = (target / "wasm32-unknown-unknown/release/sensor_batch.wasm").read_bytes()
    for name in ("indexed-job.json", "scheduled-job.json"):
        embed(sdk.parents[1] / "examples" / name, wasm, args.check)


def embed(path, wasm, check):
    original = path.read_text()
    spec = json.loads(original)["spec"]
    if "jobTemplate" in spec:
        spec = spec["jobTemplate"]["spec"]
    template = spec["template"]
    module = template["metadata"]["annotations"]["kube32.io/wasm-base64"]
    image = template["spec"]["containers"][0]["image"]
    digest = hashlib.sha256(wasm).hexdigest()
    # Preserve the compact layout of the rest of the example.
    updated = original.replace(json.dumps(module), json.dumps(base64.b64encode(wasm).decode("ascii")))
    updated = updated.replace(json.dumps(image), json.dumps("wasm://inline/sensor-batch-" + digest[:12]))
    if updated != original:
        if check:
            raise SystemExit("Rebuild the sensor-batch example and run python3 examples/sensor-batch/embed.py")
        path.write_text(updated)
    print(f"{path.name} contains {len(wasm)} bytes, sha256 {digest}")


if __name__ == "__main__":
    main()
