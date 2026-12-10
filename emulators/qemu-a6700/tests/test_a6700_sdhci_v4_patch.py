"""E9461: emulators/qemu-a6700/patch_sdhci_v4_blkcnt.py on synthetic sdhci.c / sdhci.h copies.

Covers the idempotence contract with patch_sd_emmc.py (its wp-inverted + adma64-16byte block must
stay contiguous) and the migration of trees patched by the first version, whose property order made
a reinstall define adma64-16byte twice.
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QEMU_A6700 / "patch_sdhci_v4_blkcnt.py"

WP = ('    DEFINE_PROP_BOOL("wp-inverted", SDHCIState,\n'
      "                     wp_inverted, false),\n")
ADMA = ('    DEFINE_PROP_BOOL("adma64-16byte", SDHCIState,\n'
        "                     adma64_16byte, false),\n")
V4 = '    DEFINE_PROP_BOOL("v4-blkcnt32", SDHCIState, v4_blkcnt32, false),\n'

SDHCI_C = (
    "static void get_adma_description(SDHCIState *s, ADMADescr *dscr)\n"
    "{\n"
    "    switch (SDHC_DMA_TYPE(s->hostctl1)) {\n"
    "    }\n"
    "}\n"
    "static void sdhci_data_transfer(void *opaque)\n"
    "{\n"
    "        switch (SDHC_DMA_TYPE(s->hostctl1)) {\n"
    "        }\n"
    "}\n"
    "static uint64_t sdhci_read(void *opaque, hwaddr offset, unsigned size)\n"
    "{\n"
    "    case SDHC_SYSAD:\n"
    "        ret = s->sdmasysad;\n"
    "        break;\n"
    "}\n"
    "static void sdhci_write(void *opaque, hwaddr offset, uint64_t val, unsigned size)\n"
    "{\n"
    "    case SDHC_SYSAD:\n"
    "        if (!TRANSFERRING_DATA(s->prnsts)) {\n"
    "            s->sdmasysad = (s->sdmasysad & mask) | value;\n"
    "        }\n"
    "    case SDHC_ACMD12ERRSTS:\n"
    "        MASKED_WRITE(s->acmd12errsts, mask, value & UINT16_MAX);\n"
    "}\n"
    "static const Property sdhci_properties[] = {\n" + WP + ADMA + "};\n"
)
SDHCI_H = "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */\n"


def make_tree(tmp: str, sdhci_c: str = SDHCI_C) -> Path:
    root = Path(tmp)
    (root / "hw" / "sd").mkdir(parents=True)
    (root / "include" / "hw" / "sd").mkdir(parents=True)
    (root / "hw" / "sd" / "sdhci.c").write_text(sdhci_c)
    (root / "include" / "hw" / "sd" / "sdhci.h").write_text(SDHCI_H)
    return root


def run_patch(root: Path) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class SdhciV4PatchTests(unittest.TestCase):
    def test_patch_then_idempotent(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp)
            self.assertEqual(run_patch(root).returncode, 0)
            once = (root / "hw" / "sd" / "sdhci.c").read_text()
            self.assertIn(WP + ADMA + V4, once)          # patch_sd_emmc's block stays contiguous
            self.assertEqual(once.count("switch (sdhci_v4_dma_type(s)) {"), 2)
            self.assertIn("(h & 0x3000)", once)          # HC2 bits 12 and 13 latched
            self.assertIn("bool v4_blkcnt32;", (root / "include/hw/sd/sdhci.h").read_text())
            self.assertEqual(run_patch(root).returncode, 0)
            self.assertEqual((root / "hw" / "sd" / "sdhci.c").read_text(), once)

    def test_migrates_old_order_and_duplicate(self):
        for props in (WP + V4 + ADMA, WP + ADMA + V4 + ADMA):
            with self.subTest(props=props.count("adma64")):
                with tempfile.TemporaryDirectory() as tmp:
                    root = make_tree(tmp)
                    self.assertEqual(run_patch(root).returncode, 0)
                    path = root / "hw" / "sd" / "sdhci.c"
                    text = path.read_text().replace(WP + ADMA + V4, props)
                    path.write_text(text)
                    self.assertEqual(run_patch(root).returncode, 0)
                    fixed = path.read_text()
                    self.assertEqual(fixed.count('"adma64-16byte"'), 1)
                    self.assertIn(WP + ADMA + V4, fixed)

    def test_refuses_unknown_layout(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp, SDHCI_C.replace("    case SDHC_SYSAD:\n        ret", "    case X:\n        ret"))
            res = run_patch(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unexpected layout", res.stderr)


if __name__ == "__main__":
    unittest.main()
