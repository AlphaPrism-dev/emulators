"""Hermetic source pins for the E9594 opt-ins ``cp-link-icdt-dma`` / ``cp-link-dram-write``.

No QEMU, camera, USB or SD.  The behaviour is a co-sim receipt (E9594 notes); these tests pin
the default-off, fail-closed and no-synthesis properties of the C sources so a later edit cannot
silently weaken them.
"""

import re
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
AP = (QEMU_A6700 / "hw/arm/sony-a6700.c").read_text(encoding="utf-8")
CP = (QEMU_A6700 / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")


def _body(src: str, signature: str) -> str:
    start = src.index(signature)
    end = src.index("\n}\n", start)
    return src[start:end]


class ApIcdtDmaTests(unittest.TestCase):
    def test_default_off_and_prerequisites(self):
        self.assertIn("static bool a6700_icdt_dma_on;", AP)
        self.assertIn('error_report("cp-link-icdt-dma requires cp-link and pciedma=on");', AP)
        # E9605: a hardware model, default on; =off is the flag-off control
        self.assertIn("a6700_defon_resolve", AP)
        self.assertIn("s->cp_link_icdt_dma = true;", AP)

    def test_only_bank_a_q5_list_is_routed_everything_else_keeps_the_refusal(self):
        body = _body(AP, "static bool a6700_pciedma_link_issue(")
        gate = re.search(r"if \(a6700_icdt_dma_on && bank == 0 && q == A6700_ICDT_QUEUE &&\s+"
                         r"cmd == A6700_PCIEDMA_CMD_LIST\)", body)
        self.assertIsNotNone(gate)
        self.assertLess(gate.start(), body.index('"q != 0: not pcie-if (A5/B3)"'))
        self.assertIn("#define A6700_ICDT_QUEUE        5", AP)

    def test_shape_checks_are_refusals_not_adjustments(self):
        body = _body(AP, "static bool a6700_icdt_issue(")
        flat = re.sub(r'"\s+"', "", body)
        for needle in ("still leaving over the link", "outside AP DRAM",
                       "outside the CP window", "larger than 0x400000",
                       "not 1..3 data entries"):
            self.assertIn(needle, flat)
        self.assertIn("a6700_pciedma_link_refuse(s, 0, q, cmd, why, e, n);", body)
        # the model copies the guest's own bytes; it never fabricates content
        pump = _body(AP, "static int a6700_icdt_pump(")
        self.assertIn("address_space_read(&address_space_memory", pump)
        self.assertNotIn("memset(buf", pump)

    def test_no_new_field_in_the_raw_saved_structs(self):
        pciedma = AP[AP.index("typedef struct A6700Pciedma {"):AP.index("} A6700Pciedma;")]
        self.assertNotIn("icdt", pciedma)
        link_struct = AP[AP.index("struct A6700LinkChardev {"):]
        link_struct = link_struct[:link_struct.index("\n};")]
        self.assertNotIn("icdt", link_struct)
        self.assertNotIn("tx_space", link_struct)

    def test_a_list_in_flight_blocks_pair_snapshots(self):
        body = _body(AP, "static const char *a6700_link_quiescent(")
        self.assertIn("a6700_icdt.active", body)


class LinkBacklogDrainTests(unittest.TestCase):
    """F-142 (E9646): the outbound backlog drains while paused, in order, and paces nothing."""

    def test_ap_backlog_drains_from_a_host_pollout_watch(self):
        drain = _body(AP, "static void a6700_link_txq_drain(")
        self.assertIn("qemu_chr_fe_add_watch(", drain)
        self.assertIn("G_IO_OUT", drain)
        # head-only removal: order kept, nothing dropped
        self.assertIn("g_byte_array_remove_range(a6700_link_txq_buf, 0, n);", drain)
        cb = _body(AP, "void *opaque)\n{\n    a6700_link_tx_watch = 0;")
        self.assertIn("a6700_link_txq_drain(opaque);", cb)

    def test_ap_backlog_holds_a_whole_icdt_list_and_keeps_the_struct_layout(self):
        self.assertIn("#define A6700_LINK_TXQ_BOUND       (8 * 1024 * 1024)", AP)
        self.assertIn("uint8_t txq[A6700_LINK_TXQ_MAX];", AP)   # struct text unchanged
        link_struct = AP[AP.index("struct A6700LinkChardev {"):]
        link_struct = link_struct[:link_struct.index("\n};")]
        self.assertNotIn("txq_buf", link_struct)
        self.assertNotIn("tx_watch", link_struct)

    def test_icdt_pump_is_not_paced_by_the_host_socket(self):
        pump = _body(AP, "static int a6700_icdt_pump(")
        self.assertNotIn("backlog(", pump)

    def test_cp_backlog_drains_from_a_host_pollout_watch(self):
        drain = _body(CP, "static void cp_link_txq_drain(")
        self.assertIn("qemu_chr_fe_add_watch(", drain)
        self.assertIn("static guint cp_link_tx_watch;", CP)


class CpDramWriteTests(unittest.TestCase):
    def test_default_on_since_e9605_and_fail_closed(self):
        self.assertIn("} cp_link_dram;", CP)
        self.assertIn('"WRITE space CP_DRAM while cp-link-dram-write is off"', CP)
        self.assertIn("cp-link-dram-write=on needs cp-link", CP)

    def test_window_one_part_ram_only_and_no_side_effects(self):
        body = _body(CP, "static bool cp_link_apply_dram(")
        self.assertIn("pa[0] < CP_LINK_DRAM_LOW", body)
        self.assertIn("n != 1", body)
        self.assertIn("memory_region_is_ram(mr)", body)
        for forbidden in ("qemu_set_irq", "cp_link_send(", "cp_link_publish", "bell"):
            self.assertNotIn(forbidden, body)


if __name__ == "__main__":
    unittest.main()
