"""Unit tests for multi-chip firmware packaging in scripts/release/package-firmware.py.

Uses real `esptool merge-bin` against synthetic PlatformIO and ESP-IDF build trees
covering 0x0, 0x1000, and 0x2000 bootloader offsets, variants, multi-chip manifest
splitting, and chips.json assembly.

Run from the repository root:

    python3 -m unittest tools/tests/test_package_firmware.py -v
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

from kube32_under_test import REPO
from kube32 import flash

PACKAGE_SCRIPT = os.path.join(REPO, "scripts", "release", "package-firmware.py")

try:
    import esptool  # noqa: F401
    HAVE_ESPTOOL = True
except ImportError:
    HAVE_ESPTOOL = False


def make_esp_image(payload=b""):
    """Minimal valid ESP image header (magic 0xE9) followed by payload."""
    header = bytearray(b"\xe9\x01\x02\x20" + b"\x00" * 20)
    return bytes(header) + payload


def make_partition_table():
    """Minimal binary starting with the ESP-IDF partition table magic 0xAA50."""
    return b"\xaa\x50" + b"\x00" * 30 + b"\xff" * 0x100


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()


@unittest.skipUnless(HAVE_ESPTOOL, "needs esptool installed in python3")
class TestPackageFirmware(unittest.TestCase):
    def setUp(self):
        self.tmp = os.path.realpath(tempfile.mkdtemp(prefix="kube32-pkg-fw-test-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_pkg(self, *args):
        proc = subprocess.run(
            [sys.executable, PACKAGE_SCRIPT] + [str(a) for a in args],
            cwd=REPO, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60,
        )
        return proc.returncode, proc.stdout, proc.stderr

    def make_pio_build(self, name, version="0.4.0", boot_offset=0x0, flash_mode="dio", flash_size="8MB"):
        bdir = os.path.join(self.tmp, "pio-" + name)
        os.makedirs(bdir)
        with open(os.path.join(bdir, "bootloader.bin"), "wb") as f:
            f.write(make_esp_image(b"boot-" + name.encode()))
        with open(os.path.join(bdir, "partitions.bin"), "wb") as f:
            f.write(make_partition_table())
        with open(os.path.join(bdir, "firmware.bin"), "wb") as f:
            f.write(make_esp_image(b"kube32-version:" + version.encode() + b"\x00app-payload"))
        with open(os.path.join(bdir, "flash_args"), "w") as f:
            f.write("--flash_mode %s --flash_freq 80m --flash_size %s\n" % (flash_mode, flash_size))
            f.write("%s bootloader.bin\n" % hex(boot_offset))
            f.write("0x8000 partitions.bin\n")
            f.write("0x11000 ota_data_initial.bin\n")
            f.write("0x20000 firmware.bin\n")
        return bdir

    def make_idf_build(self, chip, version="0.4.0", partitions_csv=None, flash_mode="dio",
                       flash_freq=None, flash_size=None, include_otadata=True):
        info = flash.chip_info(chip)
        boot_offset = info["bootloader_offset"]
        flash_freq = flash_freq or info["flash_freq"]
        flash_size = flash_size or info["flash_size"]
        bdir = os.path.join(self.tmp, "idf-" + chip + "-" + os.urandom(2).hex())
        os.makedirs(os.path.join(bdir, "bootloader"))
        os.makedirs(os.path.join(bdir, "partition_table"))
        os.makedirs(os.path.join(bdir, "config"))
        with open(os.path.join(bdir, "project_description.json"), "w") as f:
            json.dump({"target": chip}, f)
        if partitions_csv:
            with open(os.path.join(bdir, "config", "sdkconfig.json"), "w") as f:
                json.dump({"PARTITION_TABLE_CUSTOM_FILENAME": partitions_csv}, f)
        with open(os.path.join(bdir, "bootloader", "bootloader.bin"), "wb") as f:
            f.write(make_esp_image(b"idf-boot-" + chip.encode()))
        with open(os.path.join(bdir, "partition_table", "partition-table.bin"), "wb") as f:
            f.write(make_partition_table())
        with open(os.path.join(bdir, "kube32.bin"), "wb") as f:
            f.write(make_esp_image(b"kube32-version:" + version.encode() + b"\x00idf-app-" + chip.encode()))
        with open(os.path.join(bdir, "flash_args"), "w") as f:
            f.write("--flash_mode %s --flash_freq %s --flash_size %s\n" % (flash_mode, flash_freq, flash_size))
            f.write("%s bootloader/bootloader.bin\n" % hex(boot_offset))
            f.write("0x8000 partition_table/partition-table.bin\n")
            if include_otadata:
                f.write("0x11000 ota_data_initial.bin\n")
            f.write("0x20000 kube32.bin\n")
        return bdir

    def test_platformio_esp32s3_backward_compatible(self):
        bdir = self.make_pio_build("esp32s3", version="0.4.0", boot_offset=0x0)
        out_dir = os.path.join(self.tmp, "dist-s3")
        rc, out, err = self.run_pkg("--version", "0.4.0", "--build-dir", bdir, "--out", out_dir)
        self.assertEqual(rc, 0, out + err)

        merged = os.path.join(out_dir, "kube32-firmware-esp32s3-0.4.0.bin")
        self.assertTrue(os.path.isfile(merged))
        flash.check_image(merged, chip="esp32s3")

        # Verify NVS region (0x9000..0x11000) is all 0xFF
        with open(merged, "rb") as f:
            data = f.read()
        self.assertEqual(data[0x9000:0x11000], b"\xff" * 0x8000)

        # Verify parts + sha256 + flash.json
        flash_json = os.path.join(out_dir, "kube32-firmware-esp32s3-0.4.0-flash.json")
        with open(flash_json) as f:
            meta = json.load(f)
        self.assertEqual(meta["chip"], "esp32s3")
        self.assertEqual(meta["chip_family"], "ESP32-S3")
        self.assertEqual(meta["maturity"], "verified")
        self.assertFalse(meta["experimental"])
        self.assertEqual(meta["bootloader_offset"], 0x0)
        self.assertEqual([p["name"] for p in meta["parts"]], ["bootloader", "partitions", "otadata", "app"])
        for p in meta["parts"]:
            part_path = os.path.join(out_dir, p["file"])
            self.assertEqual(sha256_file(part_path), p["sha256"])
            self.assertTrue(os.path.isfile(part_path + ".sha256"))

        # Verified chip goes into manifest.json, NOT manifest-experimental.json
        manifest_path = os.path.join(out_dir, "manifest.json")
        self.assertTrue(os.path.isfile(manifest_path))
        self.assertFalse(os.path.exists(os.path.join(out_dir, "manifest-experimental.json")))
        with open(manifest_path) as f:
            manifest = json.load(f)
        self.assertEqual(manifest["version"], "0.4.0")
        self.assertEqual(manifest["builds"], [{
            "chipFamily": "ESP32-S3",
            "parts": [{"path": "kube32-firmware-esp32s3-0.4.0.bin", "offset": 0}],
        }])

        # chips.json + sha256
        chips_path = os.path.join(out_dir, "chips.json")
        self.assertTrue(os.path.isfile(chips_path + ".sha256"))
        with open(chips_path) as f:
            index = json.load(f)
        self.assertEqual(index["version"], "0.4.0")
        self.assertEqual(len(index["chips"]), 1)
        self.assertEqual(index["chips"][0]["id"], "esp32s3")
        self.assertEqual(index["chips"][0]["boot_offset"], 0x0)
        self.assertEqual(index["chips"][0]["sha256"], sha256_file(merged))

    def test_idf_builds_across_all_three_bootloader_offsets_and_assemble(self):
        # Cover 0x0 (esp32c3, esp32c6), 0x1000 (esp32, esp32s2), 0x2000 (esp32s31, esp32p4, esp32c5)
        targets = [
            ("esp32s3", None, "partitions.csv"),
            ("esp32s31", None, "partitions-coreboard.csv"),
            ("esp32", None, "partitions.csv"),
            ("esp32c3", None, "partitions-esp32c3.csv"),
            ("esp32c5", None, "partitions.csv"),
            ("esp32c6", None, "partitions.csv"),
            ("esp32p4", None, "partitions-coreboard.csv"),
            ("esp32s2", None, "partitions-esp32c3.csv"),
            ("esp32s3", "atoms3r-cam", "partitions.csv"),
        ]
        dist = os.path.join(self.tmp, "dist-multi")
        combined_manifest = os.path.join(self.tmp, "combined-manifest.json")

        for chip, variant, part_csv in targets:
            bdir = self.make_idf_build(chip, version="0.4.0", partitions_csv=part_csv)
            args = ["--version", "0.4.0", "--build-dir", bdir, "--out", dist, "--merge-manifest", combined_manifest]
            if variant:
                args += ["--chip", chip, "--variant", variant]
            rc, out, err = self.run_pkg(*args)
            self.assertEqual(rc, 0, "chip=%s variant=%s:\n%s\n%s" % (chip, variant, out, err))

            tid = flash.target_id(chip, variant)
            merged = os.path.join(dist, "kube32-firmware-%s-0.4.0.bin" % tid)
            # Every packaged merged binary must pass kube32 flash check_image() for its chip
            flash.check_image(merged, chip=chip)
            with open(merged, "rb") as f:
                raw = f.read()
            boot_off = flash.chip_info(chip)["bootloader_offset"]
            self.assertEqual(raw[boot_off], 0xE9, "%s boot magic at 0x%x" % (tid, boot_off))
            self.assertEqual(raw[0x8000:0x8002], b"\xaa\x50", "%s partition magic" % tid)

        # Re-assemble cleanly into a fresh output dir from the *-flash.json files
        assembled = os.path.join(self.tmp, "assembled")
        assembled_merged = os.path.join(self.tmp, "assembled-merged.json")
        rc, out, err = self.run_pkg("--version", "0.4.0", "--assemble", dist, "--out", assembled,
                                    "--merge-manifest", assembled_merged)
        self.assertEqual(rc, 0, out + err)

        with open(os.path.join(assembled, "manifest.json")) as f:
            verified_mf = json.load(f)
        with open(os.path.join(assembled, "manifest-experimental.json")) as f:
            exp_mf = json.load(f)
        with open(os.path.join(assembled, "manifest-esp32s3-atoms3r-cam.json")) as f:
            cam_mf = json.load(f)
        with open(os.path.join(assembled, "chips.json")) as f:
            index = json.load(f)

        # Verified manifest: ESP32-S3 first, plus ESP32-S31; no emulated/experimental chips
        self.assertEqual([b["chipFamily"] for b in verified_mf["builds"]], ["ESP32-S3", "ESP32-S31"])
        # Experimental manifest: emulated + experimental default chips only
        self.assertEqual(
            [b["chipFamily"] for b in exp_mf["builds"]],
            ["ESP32", "ESP32-C3", "ESP32-C5", "ESP32-C6", "ESP32-P4", "ESP32-S2"],
        )
        # Variant manifest isolated so ESP Web Tools does not clash with default ESP32-S3
        self.assertEqual([b["chipFamily"] for b in cam_mf["builds"]], ["ESP32-S3"])
        self.assertEqual(cam_mf["builds"][0]["parts"][0]["path"], "kube32-firmware-esp32s3-atoms3r-cam-0.4.0.bin")

        # chips.json lists all 9 packaged targets with accurate maturities and manifest links
        self.assertEqual(len(index["chips"]), len(targets))
        by_id = {c["id"]: c for c in index["chips"]}
        self.assertEqual(by_id["esp32s3"]["maturity"], "verified")
        self.assertEqual(by_id["esp32s31"]["boot_offset"], 0x2000)
        self.assertEqual(by_id["esp32"]["boot_offset"], 0x1000)
        self.assertEqual(by_id["esp32c3"]["boot_offset"], 0x0)
        self.assertEqual(by_id["esp32p4"]["maturity"], "emulated")
        self.assertEqual(by_id["esp32s2"]["maturity"], "experimental")
        self.assertEqual(by_id["esp32s3-atoms3r-cam"]["maturity"], "experimental")
        self.assertEqual(index["manifests"]["verified"], "manifest.json")
        self.assertEqual(index["manifests"]["experimental"], "manifest-experimental.json")
        self.assertEqual(index["manifests"]["variants"]["esp32s3-atoms3r-cam"], "manifest-esp32s3-atoms3r-cam.json")

        # --merge-manifest (both per-target and --assemble) keeps default ESP32-S3 intact
        # and does not allow variants (atoms3r-cam) to overwrite the default chipFamily entry
        for mf_path in (combined_manifest, assembled_merged):
            with open(mf_path) as f:
                merged_mf = json.load(f)
            self.assertEqual(merged_mf["builds"][0]["chipFamily"], "ESP32-S3")
            self.assertEqual(merged_mf["builds"][0]["parts"][0]["path"], "kube32-firmware-esp32s3-0.4.0.bin")
            self.assertEqual(len(merged_mf["builds"]), 8)

    def test_refuses_version_mismatch_kit_layout_and_chip_conflict(self):
        dist = os.path.join(self.tmp, "dist-err")

        # Version mismatch
        bdir = self.make_idf_build("esp32c3", version="0.3.0")
        rc, _, err = self.run_pkg("--version", "0.4.0", "--build-dir", bdir, "--out", dist)
        self.assertNotEqual(rc, 0)
        self.assertIn("carries version '0.3.0', not '0.4.0'", err)

        # partitions-kit.csv refusal
        kit_dir = self.make_idf_build("esp32s31", version="0.4.0", partitions_csv="partitions-kit.csv")
        rc, _, err = self.run_pkg("--version", "0.4.0", "--build-dir", kit_dir, "--out", dist)
        self.assertNotEqual(rc, 0)
        self.assertIn("partitions-kit.csv", err)

        # --chip conflict with project_description.json
        p4_dir = self.make_idf_build("esp32p4", version="0.4.0")
        rc, _, err = self.run_pkg("--version", "0.4.0", "--chip", "esp32c6", "--build-dir", p4_dir, "--out", dist)
        self.assertNotEqual(rc, 0)
        self.assertIn("disagrees", err)


if __name__ == "__main__":
    unittest.main()
