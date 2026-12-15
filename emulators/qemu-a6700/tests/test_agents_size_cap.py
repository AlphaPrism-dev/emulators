"""AGENTS.md of this directory stays under its own 12,288-byte cap (F-162); detail goes to docs/."""
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]


class AgentsSizeCap(unittest.TestCase):
    def test_under_cap_and_moved_rules_linked(self):
        agents = HERE / "AGENTS.md"
        self.assertLess(agents.stat().st_size, 12_288)
        text = agents.read_text(encoding="utf-8")
        for doc in ("docs/AGENT_RULES_RE_EVIDENCE.md", "hw/AGENTS.md"):
            self.assertIn(doc, text)
            self.assertTrue((HERE / doc).is_file())


if __name__ == "__main__":
    unittest.main()
