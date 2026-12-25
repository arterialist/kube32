"""`kube32 flash`: write release firmware, or a local image, to an ESP32 board with esptool.

Also holds the canonical chip metadata and hardware maturity registry shared with
`scripts/release/package-firmware.py`.
"""
import os
import re
import sys
import time

from . import common, releases
from .common import EXIT_INPUT, EXIT_OK, err_exit, print_table
from .ports import PortError, choose_port, is_bridge, is_uart_bridge

DEFAULT_CHIP = "esp32s3"
FIRMWARE_ASSET = "kube32-firmware-esp32s3-%s.bin"
FLASH_PARTS_ASSET = "kube32-firmware-esp32s3-%s-flash.json"
BAUDS = (921600, 460800)
ESP_IMAGE_MAGIC = 0xE9
PARTITION_TABLE_OFFSET = 0x8000
PARTITION_MAGIC = b"\xaa\x50"
QUICKSTART = "https://arterialist.github.io/kube32/quickstart/"

MATURITY_RANK = {
    "verified": 0,
    "emulated": 1,
    "experimental": 2,
}

# Canonical per-chip metadata: bootloader offset (verified against esptool ROM
# targets and ESP-IDF flash_args), default flash geometry, maturity tier,
# offline emulation backends, ESP Web Tools chipFamily, and minimum esptool.
CHIPS = {
    "esp32s3": {
        "chip": "esp32s3",
        "chip_family": "ESP32-S3",
        "bootloader_offset": 0x0,
        "flash_size": "8MB",
        "flash_freq": "80m",
        "maturity": "verified",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.0",
        "partitions": "partitions.csv",
        "notes": "Verified on physical hardware (devkit, Cardputer, AtomS3 Lite)",
    },
    "esp32s31": {
        "chip": "esp32s31",
        "chip_family": "ESP32-S31",
        "bootloader_offset": 0x2000,
        "flash_size": "16MB",
        "flash_freq": "80m",
        "maturity": "verified",
        "emulation": "esp-emu",
        "min_esptool": "5.6",
        "partitions": "partitions-coreboard.csv",
        "notes": "Verified on physical hardware (CoreBoard-1, ESP-Mosaico; requires esptool>=5.6)",
    },
    "esp32": {
        "chip": "esp32",
        "chip_family": "ESP32",
        "bootloader_offset": 0x1000,
        "flash_size": "8MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.0",
        "partitions": "partitions.csv",
        "notes": "Verified in emulation only; unverified on physical hardware",
    },
    "esp32c3": {
        "chip": "esp32c3",
        "chip_family": "ESP32-C3",
        "bootloader_offset": 0x0,
        "flash_size": "4MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.0",
        "partitions": "partitions-esp32c3.csv",
        "notes": "Verified in emulation only (4 MB single-slot); unverified on physical hardware",
    },
    "esp32c5": {
        "chip": "esp32c5",
        "chip_family": "ESP32-C5",
        "bootloader_offset": 0x2000,
        "flash_size": "8MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.8",
        "partitions": "partitions.csv",
        "notes": "Verified in emulation only; unverified on physical hardware",
    },
    "esp32c6": {
        "chip": "esp32c6",
        "chip_family": "ESP32-C6",
        "bootloader_offset": 0x0,
        "flash_size": "8MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.7",
        "partitions": "partitions.csv",
        "notes": "Verified in emulation only; unverified on physical hardware",
    },
    "esp32c61": {
        "chip": "esp32c61",
        "chip_family": "ESP32-C61",
        "bootloader_offset": 0x0,
        "flash_size": "8MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "qemu",
        "min_esptool": "4.8",
        "partitions": "partitions.csv",
        "notes": "Verified in QEMU OpenETH only; unverified on physical hardware",
    },
    "esp32p4": {
        "chip": "esp32p4",
        "chip_family": "ESP32-P4",
        "bootloader_offset": 0x2000,
        "flash_size": "16MB",
        "flash_freq": "80m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.8",
        "partitions": "partitions-coreboard.csv",
        "notes": "Verified in emulation only (EMAC/OpenETH, no Wi-Fi); unverified on physical hardware",
    },
    "esp32h2": {
        "chip": "esp32h2",
        "chip_family": "ESP32-H2",
        "bootloader_offset": 0x0,
        "flash_size": "4MB",
        "flash_freq": "48m",
        "maturity": "emulated",
        "emulation": "esp-emu, qemu",
        "min_esptool": "4.7",
        "partitions": "partitions-esp32c3.csv",
        "notes": "Verified in emulation only (no Wi-Fi; serial/OpenETH); unverified on physical hardware",
    },
    "esp32s2": {
        "chip": "esp32s2",
        "chip_family": "ESP32-S2",
        "bootloader_offset": 0x1000,
        "flash_size": "4MB",
        "flash_freq": "80m",
        "maturity": "experimental",
        "emulation": "none (compile-only)",
        "min_esptool": "4.0",
        "partitions": "partitions-esp32c3.csv",
        "notes": "Compile-only experimental target; unverified on physical hardware",
    },
}

# Known board/build variants that ship separate binaries for a chip.
VARIANTS = {
    ("esp32s3", "atoms3r-cam"): {
        "maturity": "experimental",
        "flash_size": "8MB",
        "notes": "M5Stack ATOMS3R-CAM (8 MB Octal PSRAM, GC0308 camera + quirc QR)",
    },
    ("esp32s31", "coreboard"): {
        "maturity": "verified",
        "flash_size": "16MB",
        "notes": "ESP32-S31-Function-CoreBoard-1 (16 MB flash, 16 MB PSRAM)",
    },
}

_VARIANT_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,47}$")

SETUP_HELP = """\
Set the board up on its serial console ({prog} console --port {port}). Each command
saves the setting and restarts the board:

  K32_CMD:WIFI:<ssid>:<password>     join a 2.4 GHz Wi-Fi network
  K32_CMD:AP:off                     control plane: no fallback access point
  K32_CMD:BOARD:cardputer            an M5Stack Cardputer worker
  K32_CMD:API:<control-plane-ip>     a worker: the control plane's address
  K32_CMD:STATUS                     role, network and API server address

Without Wi-Fi settings the control plane opens the access point Kube32-Cluster,
and K32_CMD:APPASS prints its password. Guide: {guide}
"""


def normalize_chip(chip):
    """Normalizes a target name such as 'ESP32-S3' or 'esp32c3' to a CHIPS key."""
    if not chip:
        return DEFAULT_CHIP
    key = str(chip).strip().lower().replace("-", "").replace("_", "")
    if key not in CHIPS:
        raise ValueError("unknown chip '%s' (supported: %s)" % (chip, ", ".join(CHIPS)))
    return key


def normalize_variant(variant):
    """Validates and normalizes an optional build variant name."""
    if not variant:
        return None
    v = str(variant).strip().lower()
    if not _VARIANT_RE.match(v):
        raise ValueError("invalid variant '%s' (use lowercase letters, digits and hyphens)" % variant)
    return v


def chip_info(chip):
    """Metadata dict for `chip`."""
    return CHIPS[normalize_chip(chip)]


def effective_maturity(chip, variant=None):
    """Combined maturity ('verified', 'emulated', or 'experimental') for a chip and optional variant."""
    info = chip_info(chip)
    maturity = info["maturity"]
    v = normalize_variant(variant)
    if v:
        vmeta = VARIANTS.get((info["chip"], v))
        vm = vmeta["maturity"] if vmeta else "experimental"
        if MATURITY_RANK[vm] > MATURITY_RANK[maturity]:
            maturity = vm
    return maturity


def is_experimental_maturity(maturity):
    """True when flashing requires explicit --experimental opt-in."""
    return maturity != "verified"


def target_id(chip=DEFAULT_CHIP, variant=None):
    """Asset identifier: '<chip>' or '<chip>-<variant>'."""
    c = normalize_chip(chip)
    v = normalize_variant(variant)
    return "%s-%s" % (c, v) if v else c


def firmware_asset(release, chip=DEFAULT_CHIP, variant=None):
    return "kube32-firmware-%s-%s.bin" % (target_id(chip, variant), release)


def flash_parts_asset(release, chip=DEFAULT_CHIP, variant=None):
    return "kube32-firmware-%s-%s-flash.json" % (target_id(chip, variant), release)


def _version_tuple(text):
    nums = []
    for part in str(text).split("."):
        m = re.match(r"(\d+)", part)
        if not m:
            break
        nums.append(int(m.group(1)))
    return tuple(nums or [0])


def print_chips():
    """Prints the chip metadata and known variants tables."""
    rows = []
    for key, info in CHIPS.items():
        rows.append({
            "chip": key,
            "family": info["chip_family"],
            "maturity": info["maturity"],
            "offset": hex(info["bootloader_offset"]),
            "flash": info["flash_size"],
            "emulation": info["emulation"],
            "esptool": ">=" + info["min_esptool"],
        })
    print_table(rows, [
        ("CHIP", "chip"),
        ("FAMILY", "family"),
        ("MATURITY", "maturity"),
        ("BOOT_OFFSET", "offset"),
        ("FLASH", "flash"),
        ("EMULATION", "emulation"),
        ("ESPTOOL", "esptool"),
    ])
    if VARIANTS:
        print("\nKnown variants:")
        vrows = []
        for (chip, variant), meta in sorted(VARIANTS.items()):
            vrows.append({
                "chip": chip,
                "variant": variant,
                "maturity": effective_maturity(chip, variant),
                "flash": meta.get("flash_size", CHIPS[chip]["flash_size"]),
                "notes": meta.get("notes", ""),
            })
        print_table(vrows, [
            ("CHIP", "chip"),
            ("VARIANT", "variant"),
            ("MATURITY", "maturity"),
            ("FLASH", "flash"),
            ("NOTES", "notes"),
        ])
    print("\nTargets marked 'emulated' or 'experimental' are unverified on physical hardware and require --experimental.")


def check_image(path, chip=DEFAULT_CHIP):
    """Raises ValueError unless `path` is a merged image for `chip`: bootloader magic 0xe9 at the
    chip's bootloader offset (0x0, 0x1000, or 0x2000) and partition table at 0x8000."""
    info = chip_info(chip)
    boot_offset = info["bootloader_offset"]
    need = max(PARTITION_TABLE_OFFSET, boot_offset) + 2
    with open(path, "rb") as f:
        head = f.read(need)
    if len(head) <= boot_offset or head[boot_offset] != ESP_IMAGE_MAGIC:
        found_byte = head[boot_offset] if len(head) > boot_offset else 0
        if boot_offset == 0:
            raise ValueError("not an ESP32 image (first byte 0x%02x, expected 0xe9)" % found_byte)
        hint = ""
        for other in (0x0, 0x1000, 0x2000):
            if other != boot_offset and len(head) > other and head[other] == ESP_IMAGE_MAGIC:
                hint = "; found 0xe9 at 0x%x (wrong --chip?)" % other
                break
        raise ValueError("no %s bootloader at 0x%x (byte 0x%02x, expected 0xe9%s)"
                         % (info["chip_family"], boot_offset, found_byte, hint))
    if len(head) < PARTITION_TABLE_OFFSET + 2 or head[PARTITION_TABLE_OFFSET:PARTITION_TABLE_OFFSET + 2] != PARTITION_MAGIC:
        raise ValueError("no partition table at 0x8000: flash writes a merged image (bootloader, partition table "
                         "and firmware) at offset 0x0; a PlatformIO build flashes with scripts/flash.sh")


def esptool_argv(esptool_version, port, baud, image, bridge, chip=DEFAULT_CHIP, native_usb=None):
    """esptool arguments that write `image` (a path, written at 0x0, or a list of (offset, path))
    esptool 5 names commands and reset modes with hyphens, esptool 4 with underscores."""
    chip_key = normalize_chip(chip)
    kebab = _version_tuple(esptool_version)[0] >= 5

    def name(s):
        return s.replace("_", "-") if kebab else s.replace("-", "_")

    if native_usb is None:
        native_usb = not bridge
    before = os.environ.get("KUBE32_FLASH_BEFORE", "default-reset")
    # A reset over ESP32-S3 native USB can leave the chip in download mode; the watchdog reset does not
    default_after = "watchdog-reset" if (chip_key == "esp32s3" and native_usb) else "hard-reset"
    after = os.environ.get("KUBE32_FLASH_AFTER", default_after)
    argv = ["--chip", chip_key, "--port", port, "--baud", str(baud), "--before", name(before), "--after", name(after),
            name("write-flash")]
    if bridge:
        argv.append("-u")   # uncompressed: the paced CH340 blocks below
    parts = [(0, image)] if isinstance(image, str) else image
    for offset, path in parts:
        argv += [hex(offset), path]
    return argv


def pace_bridge_writes(esptool):
    """CH340 bridges drop bytes with esptool's default block size: write 256-byte blocks, paced."""
    loader = getattr(esptool, "loader", None)
    try:
        loader.ESPLoader.ESP_RAM_BLOCK = 256
        loader.ESPLoader.FLASH_WRITE_SIZE = 256
        if hasattr(loader, "StubMixin"):
            loader.StubMixin.FLASH_WRITE_SIZE = 256
        flash_block = loader.ESPLoader.flash_block
    except AttributeError:
        return False

    def paced_flash_block(self, data, seq, timeout=20.0, encrypted=False):
        result = flash_block(self, data, seq, timeout=20.0, encrypted=encrypted)
        time.sleep(0.0015)
        return result
    loader.ESPLoader.flash_block = paced_flash_block
    return True


def release_parts(release, out=None, chip=DEFAULT_CHIP, variant=None):
    """[(offset, path)] of a release's bootloader, partition table, otadata and app, each checked
    against its SHA-256: everything but NVS, so the board keeps its settings"""
    import json
    parts_asset = flash_parts_asset(release, chip, variant)
    with open(releases.fetch(release, parts_asset, out)) as f:
        layout = json.load(f)
    parts = []
    for p in layout.get("parts", []):
        path = releases.fetch(release, p["file"], out)
        if releases.sha256_file(path) != p["sha256"]:
            raise releases.ReleaseError("%s does not match the SHA-256 in %s" % (p["file"], parts_asset))
        parts.append((int(p["offset"]), path))
    if not parts:
        raise releases.ReleaseError("%s lists no parts" % parts_asset)
    return parts


def write_image(port, image, bauds, out=None, chip=DEFAULT_CHIP):
    """Flashes `image` (a merged image path, or [(offset, path)]) at the first baud rate that works.
    Returns None, or why every attempt failed."""
    out = out or sys.stdout
    info = chip_info(chip)
    chip_key = info["chip"]
    try:
        import esptool
    except ImportError:
        return "esptool is not installed in this Python environment (pip install esptool)"
    ver_str = getattr(esptool, "__version__", "4")
    if _version_tuple(ver_str)[:2] < _version_tuple(info["min_esptool"])[:2]:
        return ("esptool %s is too old for %s (need >= %s; upgrade with 'pip install \"esptool>=%s\"')"
                % (ver_str, chip_key, info["min_esptool"], info["min_esptool"]))
    ch340 = is_bridge(port)
    native_usb = not is_uart_bridge(port)
    loader = getattr(esptool, "loader", None)
    if loader is not None:
        for attr, value in (("DEFAULT_TIMEOUT", 30.0), ("WRITE_BLOCK_ATTEMPTS", 5)):
            if hasattr(loader, attr):
                setattr(loader, attr, value)
    if ch340 and pace_bridge_writes(esptool):
        out.write("CH340 bridge: writing 256-byte paced blocks\n")
    error = None
    for i, baud in enumerate(bauds):
        argv = esptool_argv(ver_str, port, baud, image, ch340, chip=chip_key, native_usb=native_usb)
        out.write("esptool %s\n" % " ".join(argv))
        out.flush()
        try:
            esptool.main(argv)
            return None
        except KeyboardInterrupt:
            raise
        except (Exception, SystemExit) as e:
            error = "esptool failed at %d baud: %s" % (baud, e or type(e).__name__)
            if i + 1 < len(bauds):
                out.write("%s; retrying at %d baud\n" % (error, bauds[i + 1]))
    return error


def cmd_flash(args):
    if getattr(args, "list_chips", False):
        print_chips()
        return EXIT_OK
    try:
        chip = normalize_chip(getattr(args, "chip", DEFAULT_CHIP))
        variant = normalize_variant(getattr(args, "variant", None))
    except ValueError as e:
        return err_exit(str(e), EXIT_INPUT)

    maturity = effective_maturity(chip, variant)
    target = target_id(chip, variant)
    if is_experimental_maturity(maturity):
        detail = ("verified in emulation only — unverified on physical hardware" if maturity == "emulated"
                  else "compile-only / experimental — unverified on physical hardware")
        if not getattr(args, "experimental", False):
            return err_exit(
                "%s is marked '%s' (%s); pass --experimental to flash anyway" % (target, maturity, detail),
                EXIT_INPUT,
            )
        print("WARNING: %s is marked '%s' (%s)" % (target, maturity, detail), file=sys.stderr)

    if args.file:
        image, what = args.file, args.file
        if not os.path.isfile(image):
            return err_exit("no such file: %s" % image, EXIT_INPUT)
    else:
        try:
            release = releases.release_for(args.version, "firmware",
                                           "pass --version X.Y.Z to flash a release, or --file <image> to flash an image file")
            if args.erase_settings:
                image = releases.fetch(release, firmware_asset(release, chip, variant))
            else:
                image = release_parts(release, chip=chip, variant=variant)
        except releases.ReleaseError as e:
            return err_exit(str(e), EXIT_INPUT)
        what = "kube32 %s" % release if (chip == DEFAULT_CHIP and not variant) else "kube32 %s (%s)" % (release, target)
    if isinstance(image, str):
        try:
            check_image(image, chip=chip)
        except (OSError, ValueError) as e:
            return err_exit("%s: %s" % (image, e), EXIT_INPUT)
        print("writing the whole image from 0x0: the board's stored settings (Wi-Fi, node name, cluster) are erased")
    else:
        print("writing the bootloader, partition table and firmware: the board keeps its stored settings")
    try:
        port = choose_port(args.port)
    except PortError as e:
        return err_exit(str(e), EXIT_INPUT)
    except ImportError:
        return err_exit("pyserial is not installed in this Python environment: pass --port", EXIT_INPUT)
    print("flashing %s to %s" % (what, port))
    error = write_image(port, image, (args.baud,) if args.baud else BAUDS, chip=chip)
    if error:
        return err_exit("%s (see https://arterialist.github.io/kube32/flashing-troubleshooting/)" % error, EXIT_INPUT)
    print("\nflashed %s with %s\n" % (port, what))
    print(SETUP_HELP.format(prog=common.PROG, port=port, guide=QUICKSTART))
    if args.console is False:
        return EXIT_OK
    if args.console is None:
        if not (sys.stdin.isatty() and sys.stdout.isatty()):
            return EXIT_OK
        try:
            answer = input("Open the serial console now? [Y/n] ").strip().lower()
        except EOFError:
            return EXIT_OK
        if answer not in ("", "y", "yes"):
            return EXIT_OK
    from . import console
    return console.run(port)
