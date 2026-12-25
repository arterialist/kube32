#!/usr/bin/env python3
"""Package a kube32 firmware build (PlatformIO or ESP-IDF) as release assets.

    scripts/release/package-firmware.py --version 0.4.0 [--chip esp32s3] [--variant <name>] \\
        [--maturity verified|emulated|experimental] [--build-dir .pio/build/esp32s3] \\
        [--partitions partitions.csv] [--out dist] [--merge-manifest path/to/manifest.json]

    scripts/release/package-firmware.py --version 0.4.0 --assemble dist [--out dist]

Writes to the output directory, with a .sha256 file ("<sha256>  <file>", as
sha256sum writes it) next to each image and JSON index:

  kube32-firmware-<id>-<version>.bin             every part merged into one image
                                                 written at 0x0, for a first install
  kube32-firmware-<id>-<version>-bootloader.bin  the parts, each written at its own
  kube32-firmware-<id>-<version>-partitions.bin  offset: they update a board and
  kube32-firmware-<id>-<version>-otadata.bin     keep its NVS (when otadata exists)
  kube32-firmware-<id>-<version>-app.bin         (the app alone: firmware rollouts)
  kube32-firmware-<id>-<version>-flash.json      the parts, offsets, sizes, SHA-256s,
                                                 maturity, and flash settings
  manifest.json                                  ESP Web Tools manifest (verified chips)
  manifest-experimental.json                     ESP Web Tools manifest (emulated/experimental chips)
  manifest-<id>.json                             ESP Web Tools manifest for board variants
  chips.json                                     metadata index of all packaged chips/variants

where <id> is <chip> or <chip>-<variant>.

Offsets and flash settings are read from the build's flash_args (preferring exact
build offsets and falling back to the shared chip registry in python/src/kube32/flash.py)
and validated against the partition table CSV. The merged image runs from 0x0 to the
end of the app and fills gaps with 0xff, erasing NVS while leaving journal/storage
untouched. Fails when the app image does not carry <version>.
"""
import argparse
import glob
import hashlib
import json
import os
import re
import shlex
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PYTHON_SRC = os.path.join(ROOT, "python", "src")
if PYTHON_SRC not in sys.path:
    sys.path.insert(0, PYTHON_SRC)

from kube32.flash import (  # noqa: E402
    CHIPS,
    DEFAULT_CHIP,
    ESP_IMAGE_MAGIC,
    MATURITY_RANK,
    PARTITION_MAGIC,
    PARTITION_TABLE_OFFSET,
    chip_info,
    effective_maturity,
    is_experimental_maturity,
    normalize_chip,
    normalize_variant,
    target_id,
)

CHIP = DEFAULT_CHIP
VERSION_MARKER = b"kube32-version:"


def read_partitions(path=None):
    """{name: (type, subtype, offset, size)} from a partition CSV, in table order."""
    csv_path = path or os.path.join(ROOT, "partitions.csv")
    parts = {}
    with open(csv_path) as f:
        for line in f:
            cols = [c.strip() for c in line.split("#", 1)[0].split(",")]
            if len(cols) >= 5 and cols[3]:
                parts[cols[0]] = (cols[1], cols[2], int(cols[3], 0), int(cols[4], 0))
    return parts


def _parse_sdkconfig_str(sdkconfig_path, key):
    if not os.path.isfile(sdkconfig_path):
        return None
    prefix = key + "="
    with open(sdkconfig_path) as f:
        for line in f:
            line = line.strip()
            if line.startswith(prefix):
                return line[len(prefix):].strip().strip('"')
    return None


def _parse_sdkconfig_json_str(json_path, key):
    if not os.path.isfile(json_path):
        return None
    try:
        with open(json_path) as f:
            data = json.load(f)
    except (OSError, ValueError):
        return None
    val = data.get(key)
    return str(val) if val else None


def resolve_partitions_path(build_dir, chip, explicit=None):
    """Find the partition table CSV for this build: explicit -> build sdkconfig/sdkconfig.json -> chip default -> partitions.csv."""
    candidates = []
    if explicit:
        candidates.append(explicit)
        if not os.path.isabs(explicit):
            candidates.append(os.path.join(ROOT, explicit))
    else:
        sdkconfig = os.path.join(build_dir, "sdkconfig")
        for key in ("CONFIG_PARTITION_TABLE_CUSTOM_FILENAME", "CONFIG_PARTITION_TABLE_FILENAME"):
            name = _parse_sdkconfig_str(sdkconfig, key)
            if name:
                candidates.append(os.path.join(ROOT, name))
                candidates.append(os.path.join(build_dir, name))
        sdkconfig_json = os.path.join(build_dir, "config", "sdkconfig.json")
        for key in ("PARTITION_TABLE_CUSTOM_FILENAME", "PARTITION_TABLE_FILENAME"):
            name = _parse_sdkconfig_json_str(sdkconfig_json, key)
            if name:
                candidates.append(os.path.join(ROOT, name))
                candidates.append(os.path.join(build_dir, name))
        default_name = chip_info(chip).get("partitions", "partitions.csv")
        candidates.append(os.path.join(ROOT, default_name))
        candidates.append(os.path.join(ROOT, "partitions.csv"))
    for c in candidates:
        if c and os.path.isfile(c):
            if os.path.basename(c) == "partitions-kit.csv":
                sys.exit("refused: %s uses partitions-kit.csv (ESP-Mosaico retained 2 MiB factory layout). "
                         "Use tools/kit_flash.py for ESP-Mosaico, or build with sdkconfig.coreboard "
                         "(partitions-coreboard.csv) for a standalone merged release image." % build_dir)
            return c
    sys.exit("partition table not found (checked: %s)" % ", ".join(candidates))


def detect_chip(build_dir, explicit_chip=None):
    """Determine chip target from --chip and/or build/project_description.json."""
    proj_target = None
    proj_desc = os.path.join(build_dir, "project_description.json")
    if os.path.isfile(proj_desc):
        with open(proj_desc) as f:
            raw = json.load(f).get("target")
        if raw:
            proj_target = normalize_chip(raw)
    if explicit_chip:
        chosen = normalize_chip(explicit_chip)
        if proj_target and proj_target != chosen:
            sys.exit("--chip %s disagrees with %s target %s" % (chosen, proj_desc, proj_target))
        return chosen
    return proj_target or DEFAULT_CHIP


def _classify_part(rel_path):
    name = os.path.basename(rel_path).lower()
    if name.startswith("bootloader"):
        return "bootloader"
    if name.startswith("partition"):
        return "partitions"
    if name.startswith("ota_data") or name.startswith("otadata"):
        return "otadata"
    return "app"


def read_flash_args(build_dir):
    """(flash settings, {role: offset}, {role: abs_path}) from the build's flash_args."""
    path = os.path.join(build_dir, "flash_args")
    if not os.path.isfile(path):
        return {}, {}, {}
    with open(path) as f:
        lines = [line.strip() for line in f if line.strip()]
    if not lines:
        return {}, {}, {}
    words = lines[0].split()
    settings = {}
    i = 0
    while i + 1 < len(words):
        if words[i].startswith("-"):
            settings[words[i].lstrip("-").replace("_", "-")] = words[i + 1]
            i += 2
        else:
            i += 1
    offsets = {}
    paths = {}
    for line in lines[1:]:
        parts = line.split()
        if len(parts) < 2:
            continue
        offset_str, rel_path = parts[0], parts[1]
        role = _classify_part(rel_path)
        offsets[role] = int(offset_str, 0)
        paths[role] = os.path.join(build_dir, rel_path)
    return settings, offsets, paths


def locate_sources(build_dir, arg_paths, chip):
    """Find bootloader, partitions, and app binaries in either a PlatformIO or ESP-IDF build tree."""
    fallbacks = {
        "bootloader": ("bootloader.bin", os.path.join("bootloader", "bootloader.bin")),
        "partitions": ("partitions.bin", os.path.join("partition_table", "partition-table.bin")),
        "app": ("firmware.bin", "kube32.bin"),
    }
    sources = {}
    for role, names in fallbacks.items():
        candidates = []
        if role in arg_paths:
            candidates.append(arg_paths[role])
        for n in names:
            p = os.path.join(build_dir, n)
            if p not in candidates:
                candidates.append(p)
        found = next((p for p in candidates if os.path.isfile(p)), None)
        if not found:
            sys.exit("missing %s image in %s (checked: %s; build for %s first)"
                     % (role, build_dir, ", ".join(candidates), chip))
        sources[role] = found
    return sources


def embedded_version(data):
    at = data.find(VERSION_MARKER)
    if at < 0:
        return None
    end = data.find(b"\0", at)
    if end < 0:
        return None
    return data[at + len(VERSION_MARKER):end].decode("ascii", "replace")


def sha256_of(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def write_sha256(path):
    digest = sha256_of(path)
    with open(path + ".sha256", "w") as f:
        f.write("%s  %s\n" % (digest, os.path.basename(path)))
    return digest


def _esptool_major_version(esptool_cmd):
    try:
        out = subprocess.check_output(esptool_cmd + ["version"], stderr=subprocess.STDOUT, text=True, timeout=10)
        m = re.search(r"v?(\d+)\.(\d+)", out)
        if m:
            return int(m.group(1))
    except Exception:
        pass
    return 5


def run_merge_bin(esptool_cmd, chip, settings, order, offsets, sources, merged):
    kebab = _esptool_major_version(esptool_cmd) >= 5
    merge_sub = "merge-bin" if kebab else "merge_bin"
    opt = (lambda s: "--" + s.replace("_", "-")) if kebab else (lambda s: "--" + s.replace("-", "_"))
    cmd = list(esptool_cmd) + [
        "--chip", chip, merge_sub, "-o", merged,
        opt("flash-mode"), settings["flash-mode"],
        opt("flash-freq"), settings["flash-freq"],
        opt("flash-size"), settings["flash-size"],
    ]
    for role in order:
        cmd += [hex(offsets[role]), sources[role]]
    subprocess.check_call(cmd)


def manifest_filename(chip, variant, maturity):
    """Route verified default chips to manifest.json, emulated/experimental default chips to
    manifest-experimental.json, and variants to their own manifest-<id>.json."""
    if variant:
        return "manifest-%s.json" % target_id(chip, variant)
    if not is_experimental_maturity(maturity):
        return "manifest.json"
    return "manifest-experimental.json"


def manifest_title(chip, variant, maturity):
    if variant:
        return "kube32 (%s %s, %s)" % (chip_info(chip)["chip_family"], variant, maturity)
    if not is_experimental_maturity(maturity):
        return "kube32"
    return "kube32 (Experimental / Emulated)"


def build_entry_for_flash(flash_data):
    return {
        "chipFamily": flash_data["chip_family"],
        "parts": [{"path": flash_data["merged"]["file"], "offset": 0}],
    }


def _manifest_sort_key(build):
    # Keep ESP32-S3 first so legacy tooling reading .builds[0] stays backward-compatible.
    family = build.get("chipFamily", "")
    return (0 if family == "ESP32-S3" else 1, family)


def upsert_manifest(path, version, title, build_entry):
    """Create or update an ESP Web Tools manifest at `path` for `version`."""
    manifest = None
    if os.path.isfile(path):
        try:
            with open(path) as f:
                existing = json.load(f)
            if isinstance(existing, dict) and existing.get("version") == version:
                manifest = existing
        except (OSError, ValueError):
            manifest = None
    if manifest is None:
        manifest = {
            "name": title,
            "version": version,
            "new_install_prompt_erase": True,
            # A first boot formats the node's storage before the console answers
            "new_install_improv_wait_time": 20,
            "builds": [],
        }
    builds = [b for b in manifest.get("builds", []) if b.get("chipFamily") != build_entry["chipFamily"]]
    builds.append(build_entry)
    builds.sort(key=_manifest_sort_key)
    manifest["builds"] = builds
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w") as f:
        json.dump(manifest, f, indent=2)
        f.write("\n")
    return manifest


def chip_index_entry(flash_data, flash_json_file, flash_json_sha256, manifest_file):
    chip = flash_data["chip"]
    variant = flash_data.get("variant")
    maturity = flash_data.get("maturity", effective_maturity(chip, variant))
    assets = {
        "merged": flash_data["merged"],
        "flash_json": {"file": flash_json_file, "sha256": flash_json_sha256},
    }
    for part in flash_data.get("parts", []):
        assets[part["name"]] = {
            "file": part["file"],
            "offset": part["offset"],
            "size": part["size"],
            "sha256": part["sha256"],
        }
    return {
        "id": target_id(chip, variant),
        "chip": chip,
        "variant": variant,
        "chip_family": flash_data["chip_family"],
        "maturity": maturity,
        "experimental": is_experimental_maturity(maturity),
        "emulation": flash_data.get("emulation", chip_info(chip)["emulation"]),
        "boot_offset": flash_data["bootloader_offset"],
        "flash_mode": flash_data["flash_mode"],
        "flash_freq": flash_data["flash_freq"],
        "flash_size": flash_data["flash_size"],
        "sha256": flash_data["merged"]["sha256"],
        "manifest": manifest_file,
        "assets": assets,
    }


def _chip_entry_sort_key(entry):
    return (
        MATURITY_RANK.get(entry.get("maturity", "experimental"), 99),
        0 if entry["chip"] == "esp32s3" and not entry.get("variant") else 1,
        entry["chip"],
        entry.get("variant") or "",
    )


def write_chips_index(out_dir, version, entries):
    ordered = sorted(entries, key=_chip_entry_sort_key)
    manifests = {}
    variants = {}
    for e in ordered:
        mf = e.get("manifest")
        if not mf:
            continue
        if e.get("variant"):
            variants[e["id"]] = mf
        elif not e.get("experimental"):
            manifests["verified"] = mf
        else:
            manifests["experimental"] = mf
    if variants:
        manifests["variants"] = variants
    index = {
        "version": version,
        "manifests": manifests,
        "chips": ordered,
    }
    path = os.path.join(out_dir, "chips.json")
    with open(path, "w") as f:
        json.dump(index, f, indent=2)
        f.write("\n")
    write_sha256(path)
    return index


def upsert_chips_index(out_dir, version, new_entry):
    path = os.path.join(out_dir, "chips.json")
    entries = []
    if os.path.isfile(path):
        try:
            with open(path) as f:
                existing = json.load(f)
            if isinstance(existing, dict) and existing.get("version") == version:
                entries = [e for e in existing.get("chips", []) if e.get("id") != new_entry["id"]]
        except (OSError, ValueError):
            entries = []
    entries.append(new_entry)
    return write_chips_index(out_dir, version, entries)


def assemble_manifests(src_dir, out_dir, version, extra_manifest=None):
    """Scan `src_dir` for kube32-firmware-*-<version>-flash.json and rebuild all manifests + chips.json."""
    pattern = os.path.join(src_dir, "kube32-firmware-*-%s-flash.json" % version)
    files = sorted(glob.glob(pattern))
    if not files:
        sys.exit("no kube32-firmware-*-%s-flash.json files found in %s" % (version, src_dir))
    os.makedirs(out_dir, exist_ok=True)
    # Remove stale manifests in out_dir before regenerating cleanly
    for stale in ("manifest.json", "manifest-experimental.json"):
        p = os.path.join(out_dir, stale)
        if os.path.isfile(p):
            os.unlink(p)
    entries = []
    for flash_path in files:
        with open(flash_path) as f:
            flash_data = json.load(f)
        if flash_data.get("version") != version:
            continue
        chip = normalize_chip(flash_data["chip"])
        variant = normalize_variant(flash_data.get("variant"))
        maturity = flash_data.get("maturity", effective_maturity(chip, variant))
        flash_data.setdefault("chip_family", chip_info(chip)["chip_family"])
        flash_data.setdefault("bootloader_offset", chip_info(chip)["bootloader_offset"])
        mf_name = manifest_filename(chip, variant, maturity)
        mf_path = os.path.join(out_dir, mf_name)
        build_entry = build_entry_for_flash(flash_data)
        upsert_manifest(mf_path, version, manifest_title(chip, variant, maturity), build_entry)
        if extra_manifest and not variant:
            upsert_manifest(extra_manifest, version, "kube32", build_entry)
        entries.append(chip_index_entry(flash_data, os.path.basename(flash_path), sha256_of(flash_path), mf_name))
    index = write_chips_index(out_dir, version, entries)
    print("assembled %d target(s) into %s: %s" % (
        len(entries), out_dir, ", ".join("%s (%s)" % (e["id"], e["maturity"]) for e in index["chips"])))
    return index


def package_build(args):
    build = args.build_dir
    if not build:
        env_name = args.variant or (normalize_chip(args.chip) if args.chip else DEFAULT_CHIP)
        build = os.path.join(ROOT, ".pio", "build", env_name)

    try:
        chip = detect_chip(build, args.chip)
        variant = normalize_variant(args.variant)
    except ValueError as e:
        sys.exit(str(e))

    info = chip_info(chip)
    maturity = args.maturity or effective_maturity(chip, variant)
    if maturity not in MATURITY_RANK:
        sys.exit("invalid maturity %r (expected verified, emulated, or experimental)" % maturity)

    settings, offsets, arg_paths = read_flash_args(build)
    sources = locate_sources(build, arg_paths, chip)

    with open(sources["app"], "rb") as f:
        found = embedded_version(f.read())
    if found != args.version:
        sys.exit("%s carries version %r, not %r: build with KUBE32_VERSION=%s"
                 % (sources["app"], found, args.version, args.version))

    partitions_csv = resolve_partitions_path(build, chip, args.partitions)
    table = read_partitions(partitions_csv)

    otadata = next((p for p in table.values() if p[0] == "data" and p[1] == "ota"), None)
    app_slots = [p for p in table.values() if p[0] == "app" and p[1] != "test"]
    if not app_slots:
        app_slots = [p for p in table.values() if p[0] == "app"]
    if not app_slots:
        sys.exit("%s has no app partition" % partitions_csv)
    first_app = next((p for p in app_slots if p[1] in ("ota_0", "factory")), app_slots[0])
    nvs = table.get("nvs")

    # Prefer exact offsets from flash_args; fall back to chip table / partition CSV
    offsets.setdefault("bootloader", info["bootloader_offset"])
    offsets.setdefault("partitions", PARTITION_TABLE_OFFSET)
    if otadata is not None:
        offsets.setdefault("otadata", otadata[2])
    offsets.setdefault("app", first_app[2])

    if otadata is not None and offsets.get("otadata") != otadata[2]:
        sys.exit("flash_args %s disagrees with %s (otadata 0x%x, first app slot 0x%x)"
                 % (offsets, os.path.basename(partitions_csv), otadata[2], first_app[2]))
    if offsets.get("app") != first_app[2]:
        sys.exit("flash_args %s disagrees with %s (first app slot 0x%x)"
                 % (offsets, os.path.basename(partitions_csv), first_app[2]))

    smallest_slot = min(p[3] for p in app_slots)
    if os.path.getsize(sources["app"]) > smallest_slot:
        sys.exit("%s is larger than the app slots (%d > %d)"
                 % (sources["app"], os.path.getsize(sources["app"]), smallest_slot))

    # Normalize flash settings with safe per-chip defaults
    flash_mode = settings.get("flash-mode") or "dio"
    flash_freq = settings.get("flash-freq") or info["flash_freq"]
    flash_size = settings.get("flash-size") or info["flash_size"]
    if flash_mode == "keep":
        flash_mode = "dio"
    if flash_freq == "keep":
        flash_freq = info["flash_freq"]
    if flash_size in ("detect", "keep"):
        flash_size = info["flash_size"]
    settings = {"flash-mode": flash_mode, "flash-freq": flash_freq, "flash-size": flash_size}

    os.makedirs(args.out, exist_ok=True)
    tid = target_id(chip, variant)
    base = "kube32-firmware-%s-%s" % (tid, args.version)

    if otadata is not None:
        # Erased otadata: the bootloader starts the first app slot, where the app goes
        sources["otadata"] = os.path.join(args.out, base + "-otadata.bin")
        with open(sources["otadata"], "wb") as f:
            f.write(b"\xff" * otadata[3])
    else:
        offsets.pop("otadata", None)

    order = sorted(offsets, key=offsets.get)
    if nvs is not None:
        for role in order:
            start, end = offsets[role], offsets[role] + os.path.getsize(sources[role])
            if start < nvs[2] + nvs[3] and nvs[2] < end:
                sys.exit("%s (0x%x to 0x%x) overlaps NVS" % (role, start, end))

    esptool_cmd = shlex.split(args.esptool) if args.esptool else [sys.executable, "-m", "esptool"]
    merged = os.path.join(args.out, base + ".bin")
    run_merge_bin(esptool_cmd, chip, settings, order, offsets, sources, merged)

    # Each part as the merged image holds it (esptool sets the bootloader's
    # flash settings), so the parts and the merged image write the same bytes
    with open(merged, "rb") as f:
        image = f.read()

    boot_off = offsets["bootloader"]
    part_off = offsets["partitions"]
    if len(image) <= boot_off or image[boot_off] != ESP_IMAGE_MAGIC:
        sys.exit("merged image missing ESP32 bootloader magic 0xe9 at 0x%x" % boot_off)
    if len(image) < part_off + 2 or image[part_off:part_off + 2] != PARTITION_MAGIC:
        sys.exit("merged image missing partition table magic 0xaa50 at 0x%x" % part_off)

    flash = {
        "chip": chip,
        "chip_family": info["chip_family"],
        "variant": variant,
        "maturity": maturity,
        "experimental": is_experimental_maturity(maturity),
        "emulation": info["emulation"],
        "version": args.version,
        "bootloader_offset": boot_off,
        "flash_mode": settings["flash-mode"],
        "flash_freq": settings["flash-freq"],
        "flash_size": settings["flash-size"],
        "parts": [],
    }
    for role in order:
        path = os.path.join(args.out, "%s-%s.bin" % (base, role))
        size = os.path.getsize(sources[role])
        with open(path, "wb") as f:
            f.write(image[offsets[role]:offsets[role] + size])
        flash["parts"].append({
            "name": role,
            "offset": offsets[role],
            "size": size,
            "file": os.path.basename(path),
            "sha256": write_sha256(path),
        })
    if nvs is not None and nvs[2] + nvs[3] <= len(image):
        if image[nvs[2]:nvs[2] + nvs[3]] != b"\xff" * nvs[3]:
            sys.exit("the merged image does not erase NVS")
    flash["merged"] = {
        "file": os.path.basename(merged),
        "offset": 0,
        "size": len(image),
        "sha256": write_sha256(merged),
    }
    flash_json = os.path.join(args.out, base + "-flash.json")
    with open(flash_json, "w") as f:
        json.dump(flash, f, indent=2)
        f.write("\n")
    flash_json_sha = write_sha256(flash_json)

    mf_name = manifest_filename(chip, variant, maturity)
    mf_path = os.path.join(args.out, mf_name)
    build_entry = build_entry_for_flash(flash)
    upsert_manifest(mf_path, args.version, manifest_title(chip, variant, maturity), build_entry)
    if args.merge_manifest and not variant:
        merge_path = args.merge_manifest
        if os.path.abspath(merge_path) != os.path.abspath(mf_path):
            upsert_manifest(merge_path, args.version, manifest_title(chip, variant, maturity), build_entry)

    entry = chip_index_entry(flash, os.path.basename(flash_json), flash_json_sha, mf_name)
    upsert_chips_index(args.out, args.version, entry)

    nvs_note = ("NVS (0x%x to 0x%x) erased; " % (nvs[2], nvs[2] + nvs[3])) if nvs is not None else ""
    print("[%s, %s] merged image: 0x0 to 0x%x, %sparts: %s -> %s" % (
        tid, maturity, len(image), nvs_note,
        ", ".join("%s at 0x%x" % (r, offsets[r]) for r in order), mf_name))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--version", required=True, help="release version, without the v")
    ap.add_argument("--chip", help="target Espressif chip (auto-detected from project_description.json, else esp32s3)")
    ap.add_argument("--variant", help="optional build variant (e.g. atoms3r-cam, coreboard)")
    ap.add_argument("--maturity", choices=tuple(MATURITY_RANK),
                    help="override hardware maturity (default from shared chip registry)")
    ap.add_argument("--build-dir", help="PlatformIO or ESP-IDF build directory (default .pio/build/<variant|chip>)")
    ap.add_argument("--partitions", help="partition table CSV (default auto-detected from build sdkconfig or chip table)")
    ap.add_argument("--out", help="output directory (default dist, or --assemble dir when assembling)")
    ap.add_argument("--merge-manifest", help="also merge this target's build entry into the given manifest JSON path")
    ap.add_argument("--assemble", metavar="DIR",
                    help="assemble manifest.json, manifest-experimental.json and chips.json from all *-flash.json in DIR")
    ap.add_argument("--esptool", help="override esptool command (default: '<python> -m esptool')")
    args = ap.parse_args(argv)

    if args.assemble:
        out_dir = args.out or args.assemble
        assemble_manifests(args.assemble, out_dir, args.version, extra_manifest=args.merge_manifest)
        return
    if not args.out:
        args.out = os.path.join(ROOT, "dist")
    package_build(args)


if __name__ == "__main__":
    main()
