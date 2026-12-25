#!/usr/bin/env bash
# Flash a kube32 build to one board.
#
#   scripts/flash.sh <serial port> [baud]
#   scripts/flash.sh [--chip <target>] [--env <pio env>] [--flash-mode <mode>] <serial port> [baud]
#   scripts/flash.sh --build <idf.py build directory> [--chip <target>] <serial port> [baud]
#
# Writes the bootloader (at the chip's ROM offset: 0x0, 0x1000, or 0x2000), the
# partition table (0x8000), an empty otadata partition and the firmware into the
# first app slot, at the offsets the partition table gives: the board boots the
# image just flashed, whichever slot a firmware rollout had switched it to. NVS
# and the object store journal are left as they are.
#
# Without --build it flashes the PlatformIO build (.pio/build/<env>, defaulting
# to esp32s3), building it first if the images are missing. PlatformIO is taken
# from PATH, then from $PLATFORMIO_CORE_DIR or ~/.platformio. With --build it
# flashes an idf.py build of any target (ESP32-S3, S31, C3, C5, C6, C61, P4, H2,
# S2, ESP32) as that directory's flash_args lists it.
#
# Flash SPI mode is taken from flash_args (preferred) or sdkconfig.<env>,
# falling back to dio (override with --flash-mode dio|qio).
#
# esptool comes from $KUBE32_PYTHON, PlatformIO's virtualenv or python3 on
# PATH, the first with an esptool new enough for the chip: the ESP32-S31
# needs esptool 5.6 or later.
set -e

PROJECT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$PROJECT_DIR"

usage() {
    echo "usage: scripts/flash.sh [--build <idf.py build dir>] [--chip <target>] [--env <pio env>] [--flash-mode <dio|qio>] [--dry-run] <serial port> [baud]" >&2
    echo "       (or set KUBE32_SERIAL_PORT)" >&2
}

BUILD_DIR=""
CHIP_ARG=""
PIO_ENV=""
FLASH_MODE_ARG=""
DRY_RUN=0
POSITIONAL=()

while [ $# -gt 0 ]; do
    case "$1" in
        --build)
            [ $# -ge 2 ] || { usage; exit 2; }
            BUILD_DIR="$2"
            shift 2
            ;;
        --chip)
            [ $# -ge 2 ] || { usage; exit 2; }
            CHIP_ARG="$2"
            shift 2
            ;;
        --env)
            [ $# -ge 2 ] || { usage; exit 2; }
            PIO_ENV="$2"
            shift 2
            ;;
        --flash-mode)
            [ $# -ge 2 ] || { usage; exit 2; }
            FLASH_MODE_ARG="$2"
            shift 2
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            while [ $# -gt 0 ]; do POSITIONAL+=("$1"); shift; done
            ;;
        -*)
            echo "unknown option: $1" >&2
            usage
            exit 2
            ;;
        *)
            POSITIONAL+=("$1")
            shift
            ;;
    esac
done

PORT="${POSITIONAL[0]:-${KUBE32_SERIAL_PORT:-}}"
BAUD="${POSITIONAL[1]:-460800}"
if [ -z "$PORT" ]; then
    usage
    exit 2
fi

if [ -n "$BUILD_DIR" ]; then
    if [ ! -f "$BUILD_DIR/flash_args" ]; then
        echo "$BUILD_DIR has no flash_args: build it with idf.py -B $BUILD_DIR build" >&2
        exit 1
    fi
    BUILD_DIR="$(cd "$BUILD_DIR" && pwd)"
    if { [ -f "$BUILD_DIR/sdkconfig" ] && grep -q 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions-kit.csv"' "$BUILD_DIR/sdkconfig"; } || \
       { [ -f "$BUILD_DIR/config/sdkconfig.json" ] && grep -q '"PARTITION_TABLE_CUSTOM_FILENAME"[[:space:]]*:[[:space:]]*"partitions-kit.csv"' "$BUILD_DIR/config/sdkconfig.json"; }; then
        echo "refused: $BUILD_DIR uses partitions-kit.csv (ESP-Mosaico retained 2 MiB layout)." >&2
        echo "Use tools/kit_flash.py --build $BUILD_DIR --port <port> [--write] so bootloader/otadata/sysmeta/vibe_mode are never overwritten." >&2
        exit 1
    fi
fi

# Normalize chip name (e.g. ESP32-C3 -> esp32c3)
normalize_chip() {
    printf '%s' "$1" | tr '[:upper:]' '[:lower:]' | tr -d -- '-_'
}

if [ -n "$BUILD_DIR" ] && [ -f "$BUILD_DIR/project_description.json" ]; then
    BUILD_CHIP="$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["target"])' "$BUILD_DIR/project_description.json")"
    BUILD_CHIP="$(normalize_chip "$BUILD_CHIP")"
else
    BUILD_CHIP=""
fi

if [ -n "$CHIP_ARG" ]; then
    CHIP="$(normalize_chip "$CHIP_ARG")"
    if [ -n "$BUILD_CHIP" ] && [ "$BUILD_CHIP" != "$CHIP" ]; then
        echo "--chip $CHIP disagrees with $BUILD_DIR target $BUILD_CHIP" >&2
        exit 1
    fi
elif [ -n "$BUILD_CHIP" ]; then
    CHIP="$BUILD_CHIP"
else
    CHIP=esp32s3
fi

# Per-chip bootloader offset, default flash geometry and minimum esptool version
case "$CHIP" in
    esp32)    BOOT_OFFSET=0x1000; DEFAULT_FLASH_SIZE=8MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.0 ;;
    esp32s2)  BOOT_OFFSET=0x1000; DEFAULT_FLASH_SIZE=4MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.0 ;;
    esp32s3)  BOOT_OFFSET=0x0;    DEFAULT_FLASH_SIZE=8MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.0 ;;
    esp32s31) BOOT_OFFSET=0x2000; DEFAULT_FLASH_SIZE=16MB; DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=5.6 ;;
    esp32c3)  BOOT_OFFSET=0x0;    DEFAULT_FLASH_SIZE=4MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.0 ;;
    esp32c5)  BOOT_OFFSET=0x2000; DEFAULT_FLASH_SIZE=8MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.8 ;;
    esp32c6)  BOOT_OFFSET=0x0;    DEFAULT_FLASH_SIZE=8MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.7 ;;
    esp32c61) BOOT_OFFSET=0x0;    DEFAULT_FLASH_SIZE=8MB;  DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.8 ;;
    esp32h2)  BOOT_OFFSET=0x0;    DEFAULT_FLASH_SIZE=4MB;  DEFAULT_FLASH_FREQ=48m; MIN_ESPTOOL=4.7 ;;
    esp32p4)  BOOT_OFFSET=0x2000; DEFAULT_FLASH_SIZE=16MB; DEFAULT_FLASH_FREQ=80m; MIN_ESPTOOL=4.8 ;;
    *)
        echo "unknown chip '$CHIP' (supported: esp32, esp32s2, esp32s3, esp32s31, esp32c3, esp32c5, esp32c6, esp32c61, esp32h2, esp32p4)" >&2
        exit 2
        ;;
esac

if [ -z "$PIO_ENV" ]; then
    PIO_ENV="$CHIP"
fi

PENV="${PLATFORMIO_CORE_DIR:-$HOME/.platformio}/penv/bin"
if command -v pio >/dev/null 2>&1; then
    PIO=pio
elif [ -x "$PENV/pio" ]; then
    PIO="$PENV/pio"
else
    PIO=""
fi
# esptool ships inside PlatformIO's virtualenv; a system python3 works too
# once `pip install esptool` has run.
PYTHON=""
for candidate in "${KUBE32_PYTHON:-}" "$PENV/python3" python3; do
    [ -n "$candidate" ] || continue
    if "$candidate" -c '
import sys, esptool
have = tuple(int(x) for x in esptool.__version__.split(".")[:2])
want = tuple(int(x) for x in sys.argv[1].split("."))
sys.exit(0 if have >= want else 1)' "$MIN_ESPTOOL" 2>/dev/null; then
        PYTHON="$candidate"
        break
    fi
done
if [ -z "$PYTHON" ]; then
    if [ "$DRY_RUN" = "1" ]; then
        PYTHON="${KUBE32_PYTHON:-python3}"
    else
        echo "no esptool $MIN_ESPTOOL or later for the $CHIP: looked in \$KUBE32_PYTHON, $PENV/python3 and python3 on PATH." >&2
        echo "Install PlatformIO Core (https://platformio.org/install/cli) or run 'pip install \"esptool>=$MIN_ESPTOOL\"'." >&2
        exit 1
    fi
fi

echo "flashing $PORT ($CHIP, bootloader $BOOT_OFFSET) at $BAUD baud"

PIO_BUILD_DIR=".pio/build/$PIO_ENV"
BOOTLOADER="$PIO_BUILD_DIR/bootloader.bin"
PARTITIONS="$PIO_BUILD_DIR/partitions.bin"
FIRMWARE="$PIO_BUILD_DIR/firmware.bin"
OTADATA="$PIO_BUILD_DIR/ota_data_initial.bin"

if [ -z "$BUILD_DIR" ] && [ "$DRY_RUN" = "0" ] && { [ ! -f "$FIRMWARE" ] || [ ! -f "$BOOTLOADER" ] || [ ! -f "$PARTITIONS" ]; }; then
    if [ -z "$PIO" ]; then
        echo "no firmware images in $PIO_BUILD_DIR and no pio to build them:" >&2
        echo "pio is neither on PATH nor in $PENV. Install PlatformIO Core or set PLATFORMIO_CORE_DIR." >&2
        exit 1
    fi
    "$PIO" run -e "$PIO_ENV"
fi

"$PYTHON" - <<EOF
import sys, time, os

port = "$PORT"
baud = int("$BAUD")
chip = "$CHIP"
pio_env = "$PIO_ENV"
build_dir = "$BUILD_DIR"
boot_offset = "$BOOT_OFFSET"
default_flash_size = "$DEFAULT_FLASH_SIZE"
default_flash_freq = "$DEFAULT_FLASH_FREQ"
flash_mode_override = "$FLASH_MODE_ARG"
dry_run = "$DRY_RUN" == "1"
bootloader = "$BOOTLOADER"
partitions = "$PARTITIONS"
firmware = "$FIRMWARE"
otadata = "$OTADATA"

try:
    import esptool
    esptool_version = getattr(esptool, "__version__", "5.0")
except ImportError:
    if not dry_run:
        raise
    esptool = None
    esptool_version = "5.0"

kebab = int(str(esptool_version).split(".")[0]) >= 5
def fmt_opt(s):
    return s.replace("_", "-") if kebab else s.replace("-", "_")

def sdkconfig_val(path, key):
    if not os.path.isfile(path):
        return None
    prefix = key + "="
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith(prefix):
                return line[len(prefix):].strip().strip('"')
    return None

def resolve_otadata_size(pio_env):
    sdkcfg = "sdkconfig." + pio_env
    part_csv = sdkconfig_val(sdkcfg, "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME") or "partitions.csv"
    if not os.path.isfile(part_csv):
        part_csv = "partitions.csv"
    if os.path.isfile(part_csv):
        with open(part_csv) as f:
            for line in f:
                cols = [c.strip() for c in line.split("#", 1)[0].split(",")]
                if len(cols) >= 5 and cols[1] == "data" and cols[2] == "ota" and cols[4]:
                    return int(cols[4], 0)
    return 0x2000

def resolve_flash_part(d, rel_path, is_pio=False):
    direct = os.path.join(d, rel_path)
    if os.path.isfile(direct):
        return direct
    base = os.path.basename(rel_path).lower()
    if base.startswith("bootloader"):
        fallbacks = ("bootloader.bin", os.path.join("bootloader", "bootloader.bin"))
    elif base.startswith("partition"):
        fallbacks = ("partitions.bin", os.path.join("partition_table", "partition-table.bin"))
    elif base.startswith("ota_data") or base.startswith("otadata"):
        fallbacks = ("ota_data_initial.bin",)
    else:
        fallbacks = ("firmware.bin", "kube32.bin")
    for name in fallbacks:
        cand = os.path.join(d, name)
        if os.path.isfile(cand):
            return cand
    if base.startswith("ota_data") or base.startswith("otadata"):
        target = os.path.join(d, "ota_data_initial.bin") if is_pio else direct
        if not dry_run and not os.path.exists(target):
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with open(target, "wb") as f:
                f.write(b"\xff" * resolve_otadata_size(pio_env))
        return target
    if is_pio:
        return os.path.join(d, fallbacks[0])
    return direct

def parse_flash_args(d, is_pio=False):
    with open(os.path.join(d, "flash_args")) as f:
        lines = [l.split() for l in f if l.strip()]
    opts = []
    i = 0
    first = lines[0]
    while i < len(first):
        tok = first[i]
        if tok.startswith("--") and i + 1 < len(first):
            opts += [fmt_opt(tok), first[i + 1]]
            i += 2
        else:
            opts.append(tok)
            i += 1
    imgs = []
    for offset, path in lines[1:]:
        imgs += [offset, resolve_flash_part(d, path, is_pio=is_pio)]
    return opts, imgs

if build_dir:
    # idf.py's flash_args: the flash settings, then the bootloader (at the
    # chip's own offset), the partition table, an empty otadata and the app
    # in the first slot
    flash_opts, images = parse_flash_args(build_dir, is_pio=False)
else:
    pio_dir = os.path.dirname(firmware)
    if os.path.isfile(os.path.join(pio_dir, "flash_args")):
        flash_opts, images = parse_flash_args(pio_dir, is_pio=True)
    else:
        # Resolve partition CSV and flash mode from sdkconfig.<env> when present.
        # Note: PlatformIO esp32s3 sdkconfig.esp32s3 defaults to dio while
        # platformio.ini sets qio; honor sdkconfig.<env> unless --flash-mode overrides.
        sdkcfg = "sdkconfig." + pio_env
        part_csv = sdkconfig_val(sdkcfg, "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME") or "partitions.csv"
        if not os.path.isfile(part_csv):
            part_csv = "partitions.csv"
        otadata_offset = app_offset = None
        otadata_size = 0
        with open(part_csv) as f:
            for line in f:
                cols = [c.strip() for c in line.split("#", 1)[0].split(",")]
                if len(cols) < 5 or not cols[3]:
                    continue
                if cols[1] == "data" and cols[2] == "ota":
                    otadata_offset, otadata_size = int(cols[3], 0), int(cols[4], 0)
                elif cols[1] == "app" and cols[2] != "test" and app_offset is None:
                    app_offset = int(cols[3], 0)
        if app_offset is None:
            sys.exit(part_csv + " has no app partition")
        images = [boot_offset, bootloader, '0x8000', partitions]
        if otadata_offset is not None:
            # Erased otadata: the bootloader starts from the first app slot
            if not dry_run and not os.path.exists(otadata):
                os.makedirs(os.path.dirname(otadata), exist_ok=True)
                with open(otadata, "wb") as f:
                    f.write(b"\xff" * otadata_size)
            images += [hex(otadata_offset), otadata]
        images += [hex(app_offset), firmware]
        flash_mode = sdkconfig_val(sdkcfg, "CONFIG_ESPTOOLPY_FLASHMODE") or "dio"
        flash_size = sdkconfig_val(sdkcfg, "CONFIG_ESPTOOLPY_FLASHSIZE") or default_flash_size
        flash_freq = default_flash_freq
        flash_opts = [fmt_opt('--flash-mode'), flash_mode,
                      fmt_opt('--flash-size'), flash_size,
                      fmt_opt('--flash-freq'), flash_freq]

if flash_mode_override:
    replaced = False
    for idx in range(0, len(flash_opts) - 1):
        if flash_opts[idx] in ('--flash-mode', '--flash_mode'):
            flash_opts[idx + 1] = flash_mode_override
            replaced = True
    if not replaced:
        flash_opts += [fmt_opt('--flash-mode'), flash_mode_override]

# CH340-style USB-UART bridges (VID 0x1a86) drop bytes with esptool's default
# block size; they get 256-byte paced blocks (-u). CP210x (0x10c4) and FTDI
# (0x0403) bridges use hardware RTS/DTR reset (hard-reset) at full speed.
ch340 = False
uart_bridge = False
try:
    import serial.tools.list_ports
    for p in serial.tools.list_ports.comports():
        if p.device == port:
            if p.vid == 0x1A86:
                ch340 = True
                uart_bridge = True
            elif p.vid in (0x10C4, 0x0403):
                uart_bridge = True
except Exception:
    pass

if esptool is not None and not dry_run:
    esptool.loader.DEFAULT_TIMEOUT = 30.0
    esptool.loader.WRITE_BLOCK_ATTEMPTS = 5
    if ch340:
        print("CH340 USB-UART bridge: writing 256-byte paced blocks")
        esptool.loader.ESPLoader.ESP_RAM_BLOCK = 256
        esptool.loader.StubMixin.FLASH_WRITE_SIZE = 256
        esptool.loader.ESPLoader.FLASH_WRITE_SIZE = 256
        orig_flash_block = esptool.loader.ESPLoader.flash_block
        def paced_flash_block(self, data, seq, timeout=20.0, encrypted=False):
            res = orig_flash_block(self, data, seq, timeout=20.0, encrypted=encrypted)
            time.sleep(0.0015)
            return res
        esptool.loader.ESPLoader.flash_block = paced_flash_block

# A reset over the ESP32-S3's native USB-JTAG can leave it in download mode:
# the watchdog resets it instead. External UART bridges and other chips use hard-reset.
after = 'watchdog-reset' if chip == 'esp32s3' and not uart_bridge else 'hard-reset'
argv = [
    'esptool.py',
    '--port', port,
    '--chip', chip,
    '-b', str(baud),
    '--before', fmt_opt(os.environ.get('KUBE32_FLASH_BEFORE', 'default-reset')),
    '--after', fmt_opt(os.environ.get('KUBE32_FLASH_AFTER', after)),
    fmt_opt('write-flash'),
]
if ch340:
    argv.append('-u')
argv += flash_opts + images

if dry_run:
    print("dry-run:", " ".join(argv))
    sys.exit(0)

sys.argv = argv
esptool._main()
EOF

if [ "$DRY_RUN" = "0" ]; then
    echo "flashed $PORT"
fi
