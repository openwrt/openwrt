#!/usr/bin/env python3
"""Public IX2106 archive regression suite (Python 3, BusyBox ash, GNU tar, hexdump).

Run with: python3 -m unittest discover -s target/linux/mpc85xx/tests -v
"""
import hashlib
import os
import subprocess
import shutil
import tarfile
import tempfile
import unittest
from pathlib import Path


BASE_FILES = Path(os.environ.get(
    "IX2106_TEST_BASE_FILES", Path(__file__).resolve().parents[1] / "base-files"
))
ASH = shutil.which("busybox")
SCRIPT = BASE_FILES / "sbin/ix2106-nor"
UPGRADE_SCRIPT = BASE_FILES / "lib/upgrade/ix2106.sh"
SIZES = {
    "factory.bin": 0x20000,
    "factory-data.bin": 0x3E0000,
    "firmware.bin": 0x19C0000,
    "boot-reserved.bin": 0x240000,
}


def make_factory(path: Path, corrupt_crc: bool = False) -> None:
    data = bytearray(SIZES["factory.bin"])
    data[0x0E:0x10] = b"\x00\x02"
    data[0x10:0x16] = bytes.fromhex("020000000001")
    data[0x16:0x1C] = bytes.fromhex("020000000002")
    checksum = sum(int.from_bytes(data[i:i + 2], "big")
                   for i in range(0x0C, 0x100, 2)) & 0xFFFF
    data[0x0C:0x0E] = ((-checksum) & 0xFFFF).to_bytes(2, "big")
    if corrupt_crc:
        data[0x30] ^= 1
    path.write_bytes(data)


def set_factory_mac_count(path: Path, count: int) -> None:
    data = bytearray(path.read_bytes())
    data[0x0C:0x0E] = b"\0\0"
    data[0x0E:0x10] = count.to_bytes(2, "big")
    checksum = sum(int.from_bytes(data[i:i + 2], "big")
                   for i in range(0x0C, 0x100, 2)) & 0xFFFF
    data[0x0C:0x0E] = ((-checksum) & 0xFFFF).to_bytes(2, "big")
    path.write_bytes(data)


def create_archive(path: Path, members: dict[str, Path], extra: bool = False,
                   corrupt_firmware: bool = False, link_member: str = "",
                   manifest_mutation: str = "", duplicate_member: bool = False) -> None:
    manifest = []
    for name, member in members.items():
        digest = hashlib.sha256(member.read_bytes()).hexdigest()
        manifest.append(f"{digest}  {name}\n")
    manifest_path = path.parent / "manifest.sha256"
    manifest_path.write_text("".join(manifest), encoding="ascii")
    if manifest_mutation == "duplicate":
        manifest_path.write_text("".join(manifest) + manifest[0], encoding="ascii")
    elif manifest_mutation == "missing":
        manifest_path.write_text("".join(manifest[:-1]), encoding="ascii")
    elif manifest_mutation == "path":
        manifest_path.write_text("".join(manifest).replace("  factory.bin\n", "  ../factory.bin\n"), encoding="ascii")
    if corrupt_firmware:
        with members["firmware.bin"].open("r+b") as stream:
            stream.write(b"bad")
    with tarfile.open(path, "w") as archive:
        for name in SIZES:
            if name == link_member:
                info = tarfile.TarInfo(name)
                info.type = tarfile.SYMTYPE
                info.linkname = "factory.bin"
                archive.addfile(info)
            else:
                archive.add(members[name], arcname=name)
        if duplicate_member:
            archive.add(members["factory.bin"], arcname="factory.bin")
        archive.add(manifest_path, arcname="manifest.sha256")
        if extra:
            extra_path = path.parent / "extra"
            extra_path.write_text("x", encoding="ascii")
            archive.add(extra_path, arcname="../extra")


class ArchiveValidationTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="ix2106-test-")
        self.directory = Path(self.tmp.name)
        self.bin = self.directory / "bin"
        self.bin.mkdir()
        self.shims = self.directory / "shell-shims"
        self.shims.write_text(
            'tar() { if [ -n "${IX2106_TEST_TAR:-}" ]; then "$IX2106_TEST_TAR" "$@"; else command tar "$@"; fi; }\n'
            'mktemp() { if [ -n "${IX2106_TEST_MKTEMP:-}" ]; then "$IX2106_TEST_MKTEMP" "$@"; else command mktemp "$@"; fi; }\n'
            'hexdump() { if [ -n "${IX2106_TEST_HEXDUMP:-}" ]; then "$IX2106_TEST_HEXDUMP" "$@"; else command hexdump "$@"; fi; }\n',
            encoding="ascii",
        )
        os.environ["IX2106_TEST_SHIMS"] = str(self.shims)
        self.members: dict[str, Path] = {}
        for name, size in SIZES.items():
            path = self.directory / name
            with path.open("wb") as stream:
                stream.truncate(size)
            self.members[name] = path
        make_factory(self.members["factory.bin"])
        self.live_factory = self.directory / "live-factory.bin"
        self.live_factory.write_bytes(self.members["factory.bin"].read_bytes())
        self.live_firmware = self.directory / "live-firmware.bin"
        self.live_firmware.write_bytes(self.members["firmware.bin"].read_bytes())

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def validate(self, archive: Path) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        out = self.directory / "extract"
        out.mkdir(exist_ok=True)
        return subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$6:/usr/bin:/bin"; export PATH; validate_backup "$3" "$4" "$5"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(archive), str(self.live_factory), str(out), str(self.bin)],
            text=True, capture_output=True, env=env, check=False,
        )

    def run_restore(self, archive: Path, mtd_mode: str = "ok",
                    replace_after_validation: bool = False) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_TEST_FACTORY"] = str(self.live_factory)
        env["IX2106_TEST_FIRMWARE"] = str(self.live_firmware)
        replacement = "printf changed > \"$1\"; " if replace_after_validation else ""
        mode = "cp \"$1\" \"$IX2106_TEST_FIRMWARE\"" if mtd_mode == "ok" else (
            "return 9" if mtd_mode == "fail" else "printf mismatch > \"$IX2106_TEST_FIRMWARE\""
        )
        command = (
            '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; '
            'PATH="$3:/usr/bin:/bin"; export PATH; '
            'find_mtd_ro() { case "$1" in factory) printf "%s\\n" "$IX2106_TEST_FACTORY";; '
            'firmware) printf "%s\\n" "$IX2106_TEST_FIRMWARE";; esac; }; '
            'verify_archive_on_device() { current_factory_device "$2/current-factory.bin"; '
            'validate_backup "$1" "$2/current-factory.bin" "$2"; ' + replacement + '}; '
            'mtd() { [ "$1" = write ] || return 2; shift; ' + mode + '; }; '
            'restore_firmware "$4"'
        )
        return subprocess.run(
            [ASH, "ash", "-c", command, "sh", str(UPGRADE_SCRIPT), str(SCRIPT),
             str(self.bin), str(archive)],
            text=True, capture_output=True, env=env, check=False,
        )

    def run_install(self, image: Path, archive: Path) -> tuple[subprocess.CompletedProcess[str], list[Path]]:
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["PATH"] = f"{self.bin}:{env.get('PATH', '')}"
        mktemp_log = self.directory / "mktemp-paths"
        mktemp_log.unlink(missing_ok=True)
        env["IX2106_MKTEMP_LOG"] = str(mktemp_log)
        fake_mktemp = self.bin / "mktemp"
        fake_mktemp.write_text(
            "#!/bin/sh\npath=$(/usr/bin/mktemp \"$@\") || exit\nprintf '%s\\n' \"$path\" >> \"$IX2106_MKTEMP_LOG\"\nprintf '%s\\n' \"$path\"\n",
            encoding="ascii",
        )
        fake_mktemp.chmod(0o755)
        env["IX2106_TEST_MKTEMP"] = str(fake_mktemp)
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$3:/usr/bin:/bin"; export PATH; verify_archive_on_device() { :; }; sysupgrade() { return 7; }; install_openwrt "$5" "$6"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(archive), str(self.directory / "backup.tar"), str(image)],
            text=True, capture_output=True, env=env, check=False,
        )
        created = [Path(line) for line in mktemp_log.read_text().splitlines()] if mktemp_log.exists() else []
        return result, created

    def test_make_backup_publishes_valid_archive_and_refuses_replacement(self) -> None:
        output = self.directory / "backup.tar"
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_FIXTURE_DIR"] = str(self.directory)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        log = self.directory / "mktemp-paths"
        env["IX2106_MKTEMP_LOG"] = str(log)
        fake_mktemp = self.bin / "mktemp"
        fake_mktemp.write_text(
            "#!/bin/sh\npath=$(/usr/bin/mktemp \"$@\") || exit\nprintf '%s\\n' \"$path\" >> \"$IX2106_MKTEMP_LOG\"\nprintf '%s\\n' \"$path\"\n",
            encoding="ascii",
        )
        fake_mktemp.chmod(0o755)
        env["IX2106_TEST_MKTEMP"] = str(fake_mktemp)
        command = (
            '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; '
            'find_mtd_ro() { printf "%s/%s.bin\\n" "$IX2106_FIXTURE_DIR" "$1"; }; '
            'PATH="$3:/usr/bin:/bin"; export PATH; make_backup "$4"'
        )
        result = subprocess.run(
            [ASH, "ash", "-c", command, "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(output)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(output.is_file())
        self.assertEqual(result.stdout.split()[1], str(output))
        temp_paths = [Path(path) for path in log.read_text().splitlines()]
        self.assertTrue(temp_paths)
        self.assertTrue(all(not path.exists() for path in temp_paths))

        before = hashlib.sha256(output.read_bytes()).hexdigest()
        result = subprocess.run(
            [ASH, "ash", "-c", command, "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(output)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(hashlib.sha256(output.read_bytes()).hexdigest(), before)

    def test_backup_preserves_factory_that_fails_format_checks(self) -> None:
        make_factory(self.members["factory.bin"], corrupt_crc=True)
        output = self.directory / "invalid-factory-backup.tar"
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_FIXTURE_DIR"] = str(self.directory)
        env["PATH"] = f"{self.bin}:/usr/bin:/bin"
        command = (
            '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; '
            'find_mtd_ro() { printf "%s/%s.bin\\n" "$IX2106_FIXTURE_DIR" "$1"; }; '
            'PATH="$3:/usr/bin:/bin"; export PATH; make_backup "$4"'
        )
        result = subprocess.run(
            [ASH, "ash", "-c", command, "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(output)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("WARNING: factory data is preserved", result.stderr)
        with tarfile.open(output) as archive:
            self.assertEqual(archive.extractfile("factory.bin").read(),
                             self.members["factory.bin"].read_bytes())
            manifest = archive.extractfile("manifest.sha256").read().decode("ascii")
        expected = hashlib.sha256(self.members["factory.bin"].read_bytes()).hexdigest()
        self.assertIn(f"{expected}  factory.bin", manifest)

        self.live_factory.write_bytes(self.members["factory.bin"].read_bytes())
        self.assertNotEqual(self.validate(output).returncode, 0)

    def test_factory_checksum_rejects_short_hexdump_output(self) -> None:
        fake_hexdump = self.bin / "hexdump"
        fake_hexdump.write_text(
            "#!/bin/sh\n"
            "if [ \"${IX2106_SHORT_HEXDUMP:-}\" = 1 ] && [ \"$3\" = 12 ] && [ \"$5\" = 244 ]; then\n"
            "  i=0; while [ \"$i\" -lt 242 ]; do printf '0\\n'; i=$((i + 1)); done\n"
            "  exit 0\n"
            "fi\nexec /usr/bin/hexdump \"$@\"\n",
            encoding="ascii",
        )
        fake_hexdump.chmod(0o755)
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_SHORT_HEXDUMP"] = "1"
        env["IX2106_TEST_HEXDUMP"] = str(fake_hexdump)
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$3:/usr/bin:/bin"; export PATH; check_factory "$4"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(self.members["factory.bin"])],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("checksum data is incomplete", result.stderr)

    def test_install_openwrt_checks_image_size_and_preserves_sysupgrade_status(self) -> None:
        image = self.directory / "sysupgrade.bin"
        with image.open("wb") as stream:
            stream.truncate(27001083)
        archive = self.directory / "backup.tar"
        archive.write_bytes(b"fixture")
        result, created = self.run_install(image, archive)
        self.assertEqual(result.returncode, 7, result.stderr)
        self.assertIn("Starting standard sysupgrade -n (settings will not be preserved)", result.stdout)
        self.assertTrue(created)
        self.assertTrue(all(not path.exists() for path in created))

        with image.open("wb") as stream:
            stream.truncate(27066369)
        result, created = self.run_install(image, archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn("Starting standard sysupgrade -n (settings will not be preserved)", result.stdout)
        self.assertEqual(created, [])

    def test_extracts_each_archive_member_once(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        log = self.directory / "tar-members"
        wrapper = self.bin / "tar"
        wrapper.write_text(
            "#!/bin/sh\n"
            "if [ \"$1\" = -xOf ]; then printf '%s\\n' \"$3\" >> \"$IX2106_TAR_LOG\"; fi\n"
            "exec /usr/bin/tar \"$@\"\n",
            encoding="ascii",
        )
        wrapper.chmod(0o755)
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_TAR_LOG"] = str(log)
        env["PATH"] = f"{self.bin}:{env.get('PATH', '')}"
        env["IX2106_TEST_TAR"] = str(wrapper)
        out = self.directory / "extract-once"
        out.mkdir()
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$6:/usr/bin:/bin"; export PATH; validate_backup "$3" "$4" "$5"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(archive), str(self.live_factory), str(out), str(self.bin)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(log.read_text().splitlines(), [
            "factory.bin", "factory-data.bin", "firmware.bin",
            "boot-reserved.bin", "manifest.sha256",
        ])

    def test_pipe_failure_after_full_member_output_is_rejected(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        wrapper = self.bin / "tar-fail-after-output"
        wrapper.write_text(
            "#!/bin/sh\n/usr/bin/tar \"$@\" || exit\n"
            "[ \"$1\" = -xOf ] && [ \"$3\" = factory.bin ] && exit 9\nexit 0\n",
            encoding="ascii",
        )
        wrapper.chmod(0o755)
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_TEST_TAR"] = str(wrapper)
        out = self.directory / "extract-pipefail"
        out.mkdir()
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$6:/usr/bin:/bin"; export PATH; validate_backup "$3" "$4" "$5"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(archive), str(self.live_factory), str(out), str(self.bin)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("cannot extract factory.bin", result.stderr)

    def test_archive_changed_during_extraction_is_rejected(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        wrapper = self.bin / "tar-mutate-archive"
        wrapper.write_text(
            "#!/bin/sh\n/usr/bin/tar \"$@\" || exit\n"
            "if [ \"$1\" = -xOf ] && [ \"$3\" = firmware.bin ]; then printf x >> \"$IX2106_MUTATE_ARCHIVE\"; fi\n",
            encoding="ascii",
        )
        wrapper.chmod(0o755)
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["IX2106_TEST_TAR"] = str(wrapper)
        env["IX2106_MUTATE_ARCHIVE"] = str(archive)
        out = self.directory / "extract-mutated"
        out.mkdir()
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$6:/usr/bin:/bin"; export PATH; validate_backup "$3" "$4" "$5"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(archive), str(self.live_factory), str(out), str(self.bin)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("archive changed during validation", result.stderr)

    def test_rejects_short_member_stream_even_when_tar_succeeds(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        wrapper = self.bin / "tar"
        wrapper.write_text(
            "#!/bin/sh\n"
            "if [ \"$1\" = -xOf ] && [ \"$3\" = firmware.bin ]; then\n"
            "  /usr/bin/tar \"$@\" | head -c 16\n"
            "else\n"
            "  exec /usr/bin/tar \"$@\"\n"
            "fi\n",
            encoding="ascii",
        )
        wrapper.chmod(0o755)
        env = os.environ.copy()
        env["IX2106_NOR_LIBRARY"] = "1"
        env["PATH"] = f"{self.bin}:{env.get('PATH', '')}"
        env["IX2106_TEST_TAR"] = str(wrapper)
        out = self.directory / "extract-short"
        out.mkdir()
        result = subprocess.run(
            [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; . "$IX2106_TEST_SHIMS"; PATH="$6:/usr/bin:/bin"; export PATH; validate_backup "$3" "$4" "$5"',
             "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(archive), str(self.live_factory), str(out), str(self.bin)],
            text=True, capture_output=True, env=env, check=False,
        )
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("firmware.bin backup size mismatch", result.stderr)

    def test_accepts_valid_archive_and_same_factory(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        result = self.validate(archive)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_archive_size_limit_is_enforced_before_listing(self) -> None:
        archive = self.directory / "oversized.tar"
        with archive.open("wb") as stream:
            stream.truncate(34_000_001)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("exceeds its maximum size", result.stderr)

    def test_archive_path_symlink_is_rejected(self) -> None:
        actual = self.directory / "actual.tar"
        create_archive(actual, self.members)
        archive = self.directory / "backup.tar"
        archive.symlink_to(actual)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a regular non-symlink file", result.stderr)

    def test_factory_mac_count_boundaries(self) -> None:
        for count, accepted in ((1, False), (2, True), (27, True), (28, False)):
            with self.subTest(count=count):
                make_factory(self.members["factory.bin"])
                set_factory_mac_count(self.members["factory.bin"], count)
                result = subprocess.run(
                    [ASH, "ash", "-c", '. "$1"; IX2106_NOR_LIBRARY=1; export IX2106_NOR_LIBRARY; . "$2"; PATH="$3:/usr/bin:/bin"; export PATH; check_factory "$4"',
                     "sh", str(UPGRADE_SCRIPT), str(SCRIPT), str(self.bin), str(self.members["factory.bin"])],
                    text=True, capture_output=True, check=False,
                )
                self.assertEqual(result.returncode == 0, accepted, result.stderr)

    def test_restore_uses_verified_firmware_after_archive_replacement(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        result = self.run_restore(archive, replace_after_validation=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.live_firmware.read_bytes(), self.members["firmware.bin"].read_bytes())
        self.assertEqual(archive.read_bytes(), b"changed")

    def test_restore_reports_write_failure_and_readback_mismatch(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        failed_write = self.run_restore(archive, mtd_mode="fail")
        self.assertNotEqual(failed_write.returncode, 0)
        self.assertIn("firmware partition write failed", failed_write.stderr)

        create_archive(archive, self.members)
        mismatch = self.run_restore(archive, mtd_mode="mismatch")
        self.assertNotEqual(mismatch.returncode, 0)
        self.assertIn("readback differs", mismatch.stderr)

    def test_rejects_another_units_factory(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        self.live_factory.write_bytes(bytes(SIZES["factory.bin"]))
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("factory identity", result.stderr)

    def test_rejects_factory_crc_failure(self) -> None:
        make_factory(self.members["factory.bin"], corrupt_crc=True)
        self.live_factory.write_bytes(self.members["factory.bin"].read_bytes())
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("checksum is invalid", result.stderr)

    def test_rejects_tampered_payload(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        create_archive(archive, self.members, corrupt_firmware=True)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)

    def test_rejects_extra_or_traversal_member(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members, extra=True)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing, extra, or duplicate", result.stderr)

    def test_rejects_symlink_member(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members, link_member="firmware.bin")
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("non-regular", result.stderr)

    def test_rejects_duplicate_or_unexpected_manifest_entry(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members, manifest_mutation="duplicate")
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("manifest name mismatch", result.stderr)

    def test_rejects_missing_or_path_manifest_entry(self) -> None:
        for mutation in ("missing", "path"):
            with self.subTest(mutation=mutation):
                archive = self.directory / "backup.tar"
                create_archive(archive, self.members, manifest_mutation=mutation)
                result = self.validate(archive)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("manifest name mismatch", result.stderr)

    def test_rejects_duplicate_archive_member(self) -> None:
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members, duplicate_member=True)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing, extra, or duplicate", result.stderr)

    def test_rejects_wrong_member_size_even_with_updated_manifest(self) -> None:
        self.members["firmware.bin"].write_bytes(b"short")
        archive = self.directory / "backup.tar"
        create_archive(archive, self.members)
        result = self.validate(archive)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("firmware.bin backup size mismatch", result.stderr)


if __name__ == "__main__":
    unittest.main()
