"""Compile the public C ABI into the signature table used by kube32 check.

No device, linker or sysroot is required. A function pointer for every
declaration makes clang emit each import with its actual wasm32 type.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python/src"))
from kube32.wasm import parse_module, sig_string  # noqa: E402


def signatures():
    header = ROOT / "include/runtime/k32_app_abi.h"
    names = re.findall(r'K32_IMPORT\("([a-z0-9_]+)"\)', header.read_text())
    source = '#include "k32_app_abi.h"\n' + ''.join(
        f'__typeof__(&{name}) ref_{name} = &{name};\n' for name in names)
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / "imports.o"
        subprocess.run([os.environ.get("CLANG", "clang"), "--target=wasm32", "-ffreestanding", "-nostdlib",
                        "-I", str(header.parent), "-x", "c", "-c", "-", "-o", str(obj)],
                       input=source, text=True, check=True)
        module = parse_module(obj.read_bytes())
    table = {name: sig_string(*module.types[t]) for mod, name, kind, t in module.imports if mod == "env" and kind == 0}
    if not names or set(names) != set(table):
        sys.exit("Unexpected Wasm import set: " + str(set(names) ^ set(table)))
    return table


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="fail if the committed table is stale")
    args = parser.parse_args()
    path = ROOT / "python/src/kube32/_abi.py"
    text = "# Generated from include/runtime/k32_app_abi.h by tools/generate_abi.py\nKNOWN_IMPORTS = {\n"
    text += "".join(f'    "{name}": "{sig}",\n' for name, sig in sorted(signatures().items())) + "}\n"
    if args.check:
        if path.read_text() != text:
            sys.exit("Wasm signatures have changed. Run python3 tools/generate_abi.py")
    else:
        path.write_text(text)


if __name__ == "__main__":
    main()
