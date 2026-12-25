"""Unit tests for multi-chip flashing, port VID discovery, maturity gating, and scripts/flash.sh.

Run from the repository root:

    python3 -m unittest tools/tests/test_flash_multichip.py -v
"""
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import types
import unittest
from unittest import mock

from kube32_under_test import REPO, cli_command
from kube32 import flash, ports
from test_kube32_package import FakeEsptool, FAKE_ESPTOOL, ReleaseServer, TempDirCase, run_cli


def make_merged_image(boot_offset=0x0, partition_magic=b"\xaa\x50", size=0x9000):
    """Synthesize a merged firmware image with bootloader magic 0xE9 at `boot_offset`
    and partition table magic at 0x8000."""
    buf = bytearray(b"\xff" * max(size, boot_offset + 0x100, 0x8020))
    buf[boot_offset] = 0xE9
    if partition_magic:
        buf[0x8000:0x8000 + len(partition_magic)] = partition_magic
    return bytes(buf)


def fake_port(device, vid):
    return types.SimpleNamespace(device=device, vid=vid)


EXPECTED_OFFSETS = {
    "esp32s3": 0x0,
    "esp32s31": 0x2000,
    "esp32": 0x1000,
    "esp32c3": 0x0,
    "esp32c5": 0x2000,
    "esp32c6": 0x0,
    "esp32c61": 0x0,
    "esp32p4": 0x2000,
    "esp32h2": 0x0,
    "esp32s2": 0x1000,
}

EXPECTED_MATURITIES = {
    "esp32s3": "verified",
    "esp32s31": "verified",
    "esp32": "emulated",
    "esp32c3": "emulated",
    "esp32c5": "emulated",
    "esp32c6": "emulated",
    "esp32c61": "emulated",
    "esp32p4": "emulated",
    "esp32h2": "emulated",
    "esp32s2": "experimental",
}


class TestPortVIDDetection(unittest.TestCase):
    def test_all_four_vids_detected_in_priority_order(self):
        sample = [
            fake_port("/dev/ttyS0", None),
            fake_port("/dev/ttyUSB9", 0x9999),
            fake_port("/dev/ttyUSB_ftdi", 0x0403),
            fake_port("/dev/ttyUSB_cp210x", 0x10C4),
            fake_port("/dev/ttyUSB_ch340", 0x1A86),
            fake_port("/dev/ttyACM_native", 0x303A),
        ]
        self.assertEqual(
            ports.board_ports(sample),
            [
                ("/dev/ttyACM_native", "native USB"),
                ("/dev/ttyUSB_ch340", "CH340"),
                ("/dev/ttyUSB_cp210x", "CP210x"),
                ("/dev/ttyUSB_ftdi", "FTDI"),
            ],
        )

    def test_bridge_helpers_distinguish_ch340_from_cp210x_and_ftdi(self):
        sample = [
            fake_port("/dev/native", 0x303A),
            fake_port("/dev/ch340", 0x1A86),
            fake_port("/dev/cp210x", 0x10C4),
            fake_port("/dev/ftdi", 0x0403),
        ]
        # Only CH340 gets 256-byte paced blocks (is_bridge)
        self.assertTrue(ports.is_bridge("/dev/ch340", sample))
        self.assertFalse(ports.is_bridge("/dev/cp210x", sample))
        self.assertFalse(ports.is_bridge("/dev/ftdi", sample))
        self.assertFalse(ports.is_bridge("/dev/native", sample))

        # All 3 external bridges report is_uart_bridge=True
        for dev in ("/dev/ch340", "/dev/cp210x", "/dev/ftdi"):
            self.assertTrue(ports.is_uart_bridge(dev, sample), dev)
            self.assertFalse(ports.is_native_usb(dev, sample), dev)
        self.assertFalse(ports.is_uart_bridge("/dev/native", sample))
        self.assertTrue(ports.is_native_usb("/dev/native", sample))

    def test_choose_port_single_cp210x_and_ftdi(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("KUBE32_SERIAL_PORT", None)
            self.assertEqual(ports.choose_port(None, [fake_port("/dev/cu.SLAB_USBtoUART", 0x10C4)]),
                             "/dev/cu.SLAB_USBtoUART")
            self.assertEqual(ports.choose_port(None, [fake_port("/dev/cu.usbserial-FT1", 0x0403)]),
                             "/dev/cu.usbserial-FT1")


class TestChipMetadataAndCheckImage(TempDirCase):
    def test_registry_covers_all_ten_chips_accurately(self):
        self.assertEqual(set(flash.CHIPS.keys()), set(EXPECTED_OFFSETS.keys()))
        for chip, offset in EXPECTED_OFFSETS.items():
            info = flash.chip_info(chip)
            self.assertEqual(info["bootloader_offset"], offset, chip)
            self.assertEqual(info["maturity"], EXPECTED_MATURITIES[chip], chip)
            self.assertTrue(info["chip_family"].startswith("ESP32"), chip)
            self.assertTrue(info["flash_size"].endswith("MB"), chip)
            self.assertTrue(info["emulation"], chip)

    def test_normalize_chip_and_variant(self):
        self.assertEqual(flash.normalize_chip("ESP32-S3"), "esp32s3")
        self.assertEqual(flash.normalize_chip("esp32_p4"), "esp32p4")
        self.assertEqual(flash.normalize_chip("ESP32-S31"), "esp32s31")
        self.assertEqual(flash.normalize_chip(None), "esp32s3")
        with self.assertRaises(ValueError):
            flash.normalize_chip("esp8266")

        self.assertEqual(flash.normalize_variant("AtomS3R-Cam"), "atoms3r-cam")
        self.assertIsNone(flash.normalize_variant(""))
        with self.assertRaises(ValueError):
            flash.normalize_variant("bad/variant")

    def test_effective_maturity_for_variants(self):
        self.assertEqual(flash.effective_maturity("esp32s3"), "verified")
        self.assertEqual(flash.effective_maturity("esp32s3", "atoms3r-cam"), "experimental")
        self.assertEqual(flash.effective_maturity("esp32s31", "coreboard"), "verified")
        self.assertEqual(flash.effective_maturity("esp32s3", "unknown-custom"), "experimental")
        self.assertEqual(flash.effective_maturity("esp32c3", "coreboard"), "experimental")

    def test_check_image_validates_every_chips_bootloader_offset(self):
        for chip, boot_offset in EXPECTED_OFFSETS.items():
            img_path = os.path.join(self.tmp, "%s.bin" % chip)
            with open(img_path, "wb") as f:
                f.write(make_merged_image(boot_offset=boot_offset))
            # Passes for its own chip
            flash.check_image(img_path, chip=chip)

            # Fails when checked against a chip with a different bootloader offset
            wrong_chip = next(c for c, off in EXPECTED_OFFSETS.items() if off != boot_offset)
            with self.assertRaises(ValueError) as ctx:
                flash.check_image(img_path, chip=wrong_chip)
            if EXPECTED_OFFSETS[wrong_chip] != 0:
                self.assertIn("wrong --chip?", str(ctx.exception))

            # Fails when partition table magic at 0x8000 is missing
            no_pt = os.path.join(self.tmp, "%s-nopt.bin" % chip)
            with open(no_pt, "wb") as f:
                f.write(make_merged_image(boot_offset=boot_offset, partition_magic=b"\x00\x00"))
            with self.assertRaises(ValueError) as ctx:
                flash.check_image(no_pt, chip=chip)
            self.assertIn("no partition table at 0x8000", str(ctx.exception))

    def test_esptool_argv_per_chip_and_reset_mode(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("KUBE32_FLASH_BEFORE", None)
            os.environ.pop("KUBE32_FLASH_AFTER", None)
            # ESP32-S3 native USB -> watchdog-reset
            argv = flash.esptool_argv("5.4.0", "/dev/ttyACM0", 921600, "fw.bin", False, chip="esp32s3", native_usb=True)
            self.assertEqual(argv[:2], ["--chip", "esp32s3"])
            self.assertIn("watchdog-reset", argv)
            self.assertNotIn("-u", argv)

            # ESP32-S3 on CP210x/FTDI (not CH340, not native USB) -> hard-reset, no -u
            argv = flash.esptool_argv("5.4.0", "/dev/ttyUSB1", 921600, "fw.bin", False, chip="esp32s3", native_usb=False)
            self.assertIn("hard-reset", argv)
            self.assertNotIn("-u", argv)

            # Non-S3 chip (e.g. esp32p4) -> --chip esp32p4 and hard-reset
            argv = flash.esptool_argv("5.4.0", "/dev/ttyACM0", 921600, "fw.bin", False, chip="esp32p4", native_usb=True)
            self.assertEqual(argv[:2], ["--chip", "esp32p4"])
            self.assertIn("hard-reset", argv)

            # esptool 4.x uses underscores
            argv = flash.esptool_argv("4.8.1", "/dev/ttyUSB0", 460800, "fw.bin", True, chip="esp32c3", native_usb=False)
            self.assertEqual(argv[:2], ["--chip", "esp32c3"])
            self.assertIn("hard_reset", argv)
            self.assertIn("write_flash", argv)
            self.assertIn("-u", argv)

    def test_write_image_checks_min_esptool_version(self):
        fake_old = FakeEsptool(version="5.4.0")
        with mock.patch.dict(sys.modules, {"esptool": fake_old}), \
             mock.patch.object(flash, "is_bridge", return_value=False), \
             mock.patch.object(flash, "is_uart_bridge", return_value=False):
            err = flash.write_image("/dev/ttyACM0", "fw.bin", (921600,), out=io.StringIO(), chip="esp32s31")
        self.assertIsNotNone(err)
        self.assertIn("esptool 5.4.0 is too old for esp32s31 (need >= 5.6", err)
        self.assertEqual(fake_old.calls, [])

        fake_new = FakeEsptool(version="5.6.0")
        with mock.patch.dict(sys.modules, {"esptool": fake_new}), \
             mock.patch.object(flash, "is_bridge", return_value=False), \
             mock.patch.object(flash, "is_uart_bridge", return_value=False):
            err = flash.write_image("/dev/ttyACM0", "fw.bin", (921600,), out=io.StringIO(), chip="esp32s31")
        self.assertIsNone(err)
        self.assertEqual(fake_new.calls[0][:2], ["--chip", "esp32s31"])


class TestFlashCLIMultichip(TempDirCase):
    def setUp(self):
        super().setUp()
        self.modules = os.path.join(self.tmp, "modules")
        os.makedirs(os.path.join(self.modules, "esptool"))
        os.makedirs(os.path.join(self.modules, "serial", "tools"))
        with open(os.path.join(self.modules, "esptool", "__init__.py"), "w") as f:
            f.write(FAKE_ESPTOOL)
        with open(os.path.join(self.modules, "serial", "__init__.py"), "w") as f:
            f.write("class SerialException(OSError):\n    pass\n")
        open(os.path.join(self.modules, "serial", "tools", "__init__.py"), "w").close()
        with open(os.path.join(self.modules, "serial", "tools", "list_ports.py"), "w") as f:
            f.write("def comports():\n    return []\n")
        self.log = os.path.join(self.tmp, "esptool.jsonl")

    def flash_env(self, **extra):
        return self.env(PYTHONPATH=self.modules, FAKE_ESPTOOL_LOG=self.log, **extra)

    def calls(self):
        if not os.path.exists(self.log):
            return []
        with open(self.log) as f:
            return [json.loads(line) for line in f]

    def write_chip_image(self, chip):
        path = os.path.join(self.tmp, "%s-merged.bin" % chip)
        with open(path, "wb") as f:
            f.write(make_merged_image(boot_offset=EXPECTED_OFFSETS[chip]))
        return path

    def test_list_chips_cli(self):
        rc, out, err = run_cli("flash", "--list-chips", env=self.flash_env())
        self.assertEqual(rc, 0, err)
        for chip, offset in EXPECTED_OFFSETS.items():
            self.assertIn(chip, out)
            self.assertIn(hex(offset), out)
        self.assertIn("verified", out)
        self.assertIn("emulated", out)
        self.assertIn("experimental", out)
        self.assertIn("atoms3r-cam", out)
        self.assertIn("--experimental", out)

    def test_experimental_gate_blocks_without_flag_and_allows_with_flag(self):
        # Emulated chip (esp32c3) refused without --experimental
        c3_img = self.write_chip_image("esp32c3")
        rc, out, err = run_cli("flash", "--chip", "esp32c3", "--file", c3_img, "--port", "/dev/fake0", "--no-console",
                               env=self.flash_env())
        self.assertEqual(rc, 1)
        self.assertIn("esp32c3 is marked 'emulated'", err)
        self.assertIn("--experimental", err)
        self.assertEqual(self.calls(), [])

        # Emulated chip succeeds with --experimental and prints warning to stderr
        rc, out, err = run_cli("flash", "--chip", "esp32c3", "--experimental", "--file", c3_img, "--port", "/dev/fake0",
                               "--no-console", env=self.flash_env())
        self.assertEqual(rc, 0, out + err)
        self.assertIn("WARNING: esp32c3 is marked 'emulated'", err)
        self.assertEqual(self.calls()[-1][:2], ["--chip", "esp32c3"])

        # Experimental chip (esp32s2, boot offset 0x1000) refused without --experimental, succeeds with it
        s2_img = self.write_chip_image("esp32s2")
        rc, _, err = run_cli("flash", "--chip", "esp32s2", "--file", s2_img, "--port", "/dev/fake0", "--no-console",
                             env=self.flash_env())
        self.assertEqual(rc, 1)
        self.assertIn("esp32s2 is marked 'experimental'", err)

        rc, out, err = run_cli("flash", "--chip", "esp32s2", "--experimental", "--file", s2_img, "--port", "/dev/fake0",
                               "--no-console", env=self.flash_env())
        self.assertEqual(rc, 0, out + err)
        self.assertIn("WARNING: esp32s2 is marked 'experimental'", err)
        self.assertEqual(self.calls()[-1][:2], ["--chip", "esp32s2"])

        # Experimental variant on verified chip (esp32s3 + atoms3r-cam) requires --experimental
        s3_img = self.write_chip_image("esp32s3")
        rc, _, err = run_cli("flash", "--chip", "esp32s3", "--variant", "atoms3r-cam", "--file", s3_img,
                             "--port", "/dev/fake0", "--no-console", env=self.flash_env())
        self.assertEqual(rc, 1)
        self.assertIn("esp32s3-atoms3r-cam is marked 'experimental'", err)

        rc, out, err = run_cli("flash", "--chip", "esp32s3", "--variant", "atoms3r-cam", "--experimental",
                               "--file", s3_img, "--port", "/dev/fake0", "--no-console", env=self.flash_env())
        self.assertEqual(rc, 0, out + err)
        self.assertIn("WARNING: esp32s3-atoms3r-cam is marked 'experimental'", err)

    def test_verified_chips_work_without_experimental_flag(self):
        s3_img = self.write_chip_image("esp32s3")
        rc, out, err = run_cli("flash", "--chip", "esp32s3", "--file", s3_img, "--port", "/dev/fake0", "--no-console",
                               env=self.flash_env())
        self.assertEqual(rc, 0, out + err)
        self.assertNotIn("WARNING:", err)

        s31_img = self.write_chip_image("esp32s31")
        rc, out, err = run_cli("flash", "--chip", "esp32s31", "--file", s31_img, "--port", "/dev/fake0", "--no-console",
                               env=self.flash_env(FAKE_ESPTOOL_VERSION="5.6.0"))
        self.assertEqual(rc, 0, out + err)
        self.assertNotIn("WARNING:", err)
        self.assertEqual(self.calls()[-1][:2], ["--chip", "esp32s31"])

    def test_flash_multichip_release_downloads_chip_specific_assets(self):
        server = ReleaseServer(os.path.join(self.tmp, "www"))
        self.addCleanup(server.close)
        img = make_merged_image(boot_offset=0x2000)
        server.add("0.4.0", "kube32-firmware-esp32p4-0.4.0.bin", img)
        parts = [
            ("bootloader", 0x2000, img[0x2000:0x2100]),
            ("partitions", 0x8000, img[0x8000:0x8C00]),
            ("app", 0x20000, b"\xe9p4app"),
        ]
        layout = {"chip": "esp32p4", "version": "0.4.0", "parts": []}
        for name, offset, data in parts:
            fname = "kube32-firmware-esp32p4-0.4.0-%s.bin" % name
            server.add("0.4.0", fname, data)
            layout["parts"].append({
                "name": name, "offset": offset, "size": len(data),
                "file": fname, "sha256": hashlib.sha256(data).hexdigest(),
            })
        server.add("0.4.0", "kube32-firmware-esp32p4-0.4.0-flash.json", json.dumps(layout).encode())

        env = self.flash_env(KUBE32_RELEASES_URL=server.url, FAKE_ESPTOOL_VERSION="5.4.0")
        rc, out, err = run_cli("flash", "--chip", "esp32p4", "--experimental", "--version", "0.4.0",
                               "--port", "/dev/fake0", "--no-console", env=env)
        self.assertEqual(rc, 0, out + err)
        self.assertEqual(self.calls()[-1][:2], ["--chip", "esp32p4"])
        self.assertIn("0x2000", self.calls()[-1])
        self.assertIn("kube32 0.4.0 (esp32p4)", out)

        rc, out, err = run_cli("flash", "--chip", "esp32p4", "--experimental", "--version", "0.4.0",
                               "--erase-settings", "--port", "/dev/fake0", "--no-console", env=env)
        self.assertEqual(rc, 0, out + err)
        self.assertTrue(self.calls()[-1][-1].endswith("kube32-firmware-esp32p4-0.4.0.bin"))


class TestFlashShellScript(TempDirCase):
    FLASH_SH = os.path.join(REPO, "scripts", "flash.sh")

    def run_flash_sh(self, *args):
        proc = subprocess.run(["bash", self.FLASH_SH] + list(args), cwd=REPO,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
        return proc.returncode, proc.stdout, proc.stderr

    def test_backward_compatible_default_and_chip_offsets(self):
        # Default esp32s3 (0x0)
        rc, out, err = self.run_flash_sh("--dry-run", "/dev/fake0", "921600")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("--chip esp32s3", out)
        self.assertIn("-b 921600", out)
        self.assertIn("0x0 .pio/build/esp32s3/bootloader.bin", out)
        self.assertIn("0x8000 .pio/build/esp32s3/partitions.bin", out)

        # esp32 (0x1000)
        rc, out, err = self.run_flash_sh("--dry-run", "--chip", "esp32", "/dev/fake0")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("--chip esp32", out)
        self.assertIn("0x1000 .pio/build/esp32/bootloader.bin", out)

        # esp32p4 (0x2000) with --flash-mode qio
        rc, out, err = self.run_flash_sh("--dry-run", "--chip", "ESP32-P4", "--flash-mode", "qio", "/dev/fake0")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("--chip esp32p4", out)
        self.assertIn("0x2000 .pio/build/esp32p4/bootloader.bin", out)
        self.assertIn("qio", out)

    def test_idf_build_dir_reads_flash_args_and_project_description(self):
        bdir = os.path.join(self.tmp, "build-c5")
        os.makedirs(bdir)
        with open(os.path.join(bdir, "project_description.json"), "w") as f:
            json.dump({"target": "esp32c5"}, f)
        with open(os.path.join(bdir, "flash_args"), "w") as f:
            f.write("--flash_mode dio --flash_freq 80m --flash_size 8MB\n"
                    "0x2000 bootloader/bootloader.bin\n"
                    "0x8000 partition_table/partition-table.bin\n"
                    "0x11000 ota_data_initial.bin\n"
                    "0x20000 kube32.bin\n")
        rc, out, err = self.run_flash_sh("--dry-run", "--build", bdir, "/dev/fake0")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("--chip esp32c5", out)
        self.assertIn("0x2000 %s/bootloader/bootloader.bin" % bdir, out)
        self.assertIn("0x20000 %s/kube32.bin" % bdir, out)

        # Conflicting --chip fails
        rc, _, err = self.run_flash_sh("--dry-run", "--build", bdir, "--chip", "esp32c3", "/dev/fake0")
        self.assertNotEqual(rc, 0)
        self.assertIn("disagrees", err)

    def test_platformio_flash_args_with_idf_subpaths_resolves_top_level_bins(self):
        # PlatformIO generates flash_args with IDF-style subpaths while writing
        # top-level bootloader.bin, partitions.bin, ota_data_initial.bin, firmware.bin.
        bdir = os.path.join(self.tmp, "pio-idf-style")
        os.makedirs(bdir)
        for name in ("bootloader.bin", "partitions.bin", "ota_data_initial.bin", "firmware.bin"):
            with open(os.path.join(bdir, name), "wb") as f:
                f.write(b"\xe9" + b"\x00" * 16)
        with open(os.path.join(bdir, "flash_args"), "w") as f:
            f.write("--flash_mode dio --flash_freq 80m --flash_size 8MB\n"
                    "0x0 bootloader/bootloader.bin\n"
                    "0x8000 partition_table/partition-table.bin\n"
                    "0x11000 ota_data_initial.bin\n"
                    "0x20000 kube32.bin\n")
        rc, out, err = self.run_flash_sh("--dry-run", "--build", bdir, "--chip", "esp32s3", "/dev/fake0")
        self.assertEqual(rc, 0, out + err)
        self.assertIn("0x0 %s/bootloader.bin" % bdir, out)
        self.assertIn("0x8000 %s/partitions.bin" % bdir, out)
        self.assertIn("0x11000 %s/ota_data_initial.bin" % bdir, out)
        self.assertIn("0x20000 %s/firmware.bin" % bdir, out)
        self.assertNotIn("bootloader/bootloader.bin", out)
        self.assertNotIn("partition_table/partition-table.bin", out)
        self.assertNotIn("kube32.bin", out)

    def test_refuses_partitions_kit_csv(self):
        bdir = os.path.join(self.tmp, "build-kit")
        os.makedirs(os.path.join(bdir, "config"))
        with open(os.path.join(bdir, "flash_args"), "w") as f:
            f.write("--flash_mode dio --flash_freq 80m --flash_size 16MB\n0x2000 bootloader/bootloader.bin\n")
        with open(os.path.join(bdir, "config", "sdkconfig.json"), "w") as f:
            json.dump({"PARTITION_TABLE_CUSTOM_FILENAME": "partitions-kit.csv"}, f)
        rc, _, err = self.run_flash_sh("--dry-run", "--build", bdir, "/dev/fake0")
        self.assertNotEqual(rc, 0)
        self.assertIn("partitions-kit.csv", err)


if __name__ == "__main__":
    unittest.main()
