"""Contract of the a6700 patch series (patches/qemu-11.1.4, sources.txt; plan A.3).

Static: the series lists the patch files 1:1 and in order; no patch touches the machine sources (they are
copied from sources.txt, never patched); every sources.txt source exists in this checkout.
With A6700_QEMU_TARBALL set to a QEMU 11.1.4 tarball: the series applies in order (git apply) to a fresh
extract. Without it that check is skipped (it needs the 141 MiB tarball and about a minute).
"""
import os
import re
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path

E = Path(__file__).resolve().parents[1]     # emulators/qemu-a6700
PATCHES = E / "patches" / "qemu-11.1.4"
SOURCES = E / "sources.txt"
MACHINE_PREFIXES = ("hw/arm/sony-a6700", "hw/misc/a6700-", "hw/usb/cxd90045")
PATCH_NAME = re.compile(r"^(\d{4})-a6700-(patch-[a-z0-9_]+|build-integration)\.patch$")


def series() -> list:
    return [line.strip() for line in (PATCHES / "series").read_text(encoding="utf-8").splitlines()
            if line.strip()]


def sources() -> list:
    rows = []
    for line in SOURCES.read_text(encoding="utf-8").splitlines():
        if line.strip():
            src, dst = line.split()
            rows.append((src, dst))
    return rows


def patched_paths(patch: Path) -> set:
    out = set()
    for line in patch.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^diff --git a/(\S+) b/(\S+)$", line)
        if m:
            out.add(m.group(2))
    return out


class PatchSeriesStaticTests(unittest.TestCase):
    def test_series_lists_the_patch_files_one_to_one_in_order(self):
        names = series()
        files = sorted(p.name for p in PATCHES.glob("*.patch"))
        self.assertEqual(sorted(names), files)
        self.assertEqual(len(names), len(set(names)))
        for index, name in enumerate(names, start=1):
            m = PATCH_NAME.match(name)
            self.assertIsNotNone(m, name)
            self.assertEqual(int(m.group(1)), index, name)

    def test_no_patch_touches_a_machine_source(self):
        for name in series():
            for path in patched_paths(PATCHES / name):
                self.assertFalse(path.startswith(MACHINE_PREFIXES), "%s touches %s" % (name, path))

    def test_build_integration_touches_only_registration_and_headers(self):
        allowed = ("include/hw/", "include/exec/", "hw/arm/Kconfig", "hw/arm/meson.build")
        last = series()[-1]
        self.assertTrue(last.endswith("-a6700-build-integration.patch"), last)
        for path in patched_paths(PATCHES / last):
            self.assertTrue(path.startswith(allowed), path)

    def test_every_sources_txt_source_exists_in_this_checkout(self):
        rows = sources()
        self.assertTrue(rows)
        for src, dst in rows:
            self.assertTrue(dst.startswith(("hw/", "include/")), dst)
            self.assertTrue((E / src).is_file(), src)


@unittest.skipUnless(os.environ.get("A6700_QEMU_TARBALL"), "set A6700_QEMU_TARBALL to qemu-11.1.4.tar.xz")
class PatchSeriesApplyTests(unittest.TestCase):
    def test_series_applies_in_order_to_a_fresh_extract(self):
        tarball = Path(os.environ["A6700_QEMU_TARBALL"])
        self.assertTrue(tarball.is_file(), tarball)
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run(["tar", "-xJf", str(tarball), "-C", tmp], check=True)
            root = Path(tmp) / "qemu-11.1.4"
            self.assertTrue((root / "hw" / "arm" / "virt.c").is_file())
            for name in series():
                result = subprocess.run(["git", "apply", str(PATCHES / name)], cwd=root,
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, "%s: %s" % (name, result.stderr))


if __name__ == "__main__":
    unittest.main()
