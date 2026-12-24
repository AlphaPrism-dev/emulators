"""patch_pl330_exec_limit.py on a synthetic pl330.c: the exec line is gated once, a second run changes nothing,
and a tree without patch_pl330_log.py (or with a changed anchor) is refused without writing."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

PATCH = Path(__file__).resolve().parents[1] / "patch_pl330_exec_limit.py"

PL330_C = """static inline const PL330InsnDesc *pl330_fetch_insn(PL330Chan *ch)
{
    return NULL;
}

static inline void pl330_exec_insn(PL330Chan *ch, const PL330InsnDesc *insn)
{
    uint8_t buf[PL330_INSN_MAXSIZE];

    dma_memory_read(ch->parent->mem_as, ch->pc, buf, insn->size,
                    MEMTXATTRS_UNSPECIFIED);
    qemu_log_mask(LOG_UNIMP, "pl330-reg: exec pc 0x%x op 0x%02x\\n", (unsigned)ch->pc,
                  (unsigned)buf[0]);
    insn->exec(ch, buf[0], &buf[1], insn->size - 1);
}
"""


def run(root: Path) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class Pl330ExecLimitPatchTests(unittest.TestCase):
    def tree(self, text: str) -> Path:
        root = Path(tempfile.mkdtemp())
        (root / "hw" / "dma").mkdir(parents=True)
        (root / "hw" / "dma" / "pl330.c").write_text(text, encoding="utf-8")
        return root

    def test_gates_the_exec_line_once(self):
        root = self.tree(PL330_C)
        self.assertEqual(run(root).returncode, 0)
        once = (root / "hw" / "dma" / "pl330.c").read_text(encoding="utf-8")
        self.assertIn("if (qemu_loglevel_mask(LOG_UNIMP) && a6700_pl330_exec_allow(ch->pc, buf[0])) {", once)
        self.assertIn("bool a6700_pl330_log_full;", once)
        self.assertEqual(once.count('"pl330-reg: exec pc'), 1)
        self.assertLess(once.index("a6700_pl330_exec_allow(uint32_t pc"), once.index("pl330_exec_insn(PL330Chan"))
        self.assertEqual(run(root).returncode, 0)
        self.assertEqual((root / "hw" / "dma" / "pl330.c").read_text(encoding="utf-8"), once)

    def test_refuses_without_pl330_log_or_with_a_changed_anchor(self):
        for text in (PL330_C.replace("pl330-reg: exec", "pl330 exec"),
                     PL330_C.replace("(unsigned)buf[0]);\n    insn", "buf[0]);\n    insn")):
            root = self.tree(text)
            self.assertNotEqual(run(root).returncode, 0)
            self.assertEqual((root / "hw" / "dma" / "pl330.c").read_text(encoding="utf-8"), text)


if __name__ == "__main__":
    unittest.main()
