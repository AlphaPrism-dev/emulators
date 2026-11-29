#!/usr/bin/env python3
"""Opt-in SDHCI producer-readiness gate for the a6700 crypt-eMMC window (idempotent).

On the camera the crypt-eMMC window at 0xF8000000 is a flow-controlled FIFO.  emmc.ko writes
the SDHCI command register before starting the DMA330 move that fills the window, so the card
bound ADMA read stalls until the producer has pushed the data.  QEMU 10.0.0 runs the ADMA data
phase synchronously inside the command-register write (sdhci_send_command ->
sdhci_data_transfer -> sdhci_do_adma) and its window is plain RAM, so a write otherwise sends
the previous transfer's bytes to the card.

This patch adds a generic callback to SDHCIState.  When the machine installs it, a card-bound
ADMA descriptor whose source range is not ready is retried from the existing transfer_timer
(SDHC_TRANSFER_DELAY), and a virtual-time bound ends the wait with an ADMA error instead of a
silent success.  The callback is NULL by default, so other SDHCI users are unaffected.

usage: patch_sdhci_crypt_wait.py <qemu-source-root>
The patched files stay under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

NL = "\n"

HEADER_MARK = "dma_ready_deadline_ns"
SDHCI_MARK = "SDHC_DMA_READY_TIMEOUT_NS"

HEADER_EDITS = [
    (
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */" + NL,
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */" + NL +
        "    /*" + NL +
        "     * Optional producer-readiness gate for card-bound ADMA descriptors" + NL +
        "     * (sony-a6700 crypt-window-wait).  The callback returns true when the" + NL +
        "     * source range may be read; when it returns false the descriptor is" + NL +
        "     * retried from transfer_timer.  NULL disables the gate." + NL +
        "     */" + NL +
        "    bool (*dma_ready)(void *opaque, uint64_t addr, uint32_t len);" + NL +
        "    void *dma_ready_opaque;" + NL +
        "    int64_t dma_ready_deadline_ns;" + NL,
    ),
    (
        "    void *dma_ready_opaque;" + NL,
        "    void *dma_ready_opaque;" + NL +
        "    /*" + NL +
        "     * True for a DMA range that is a device-backed window.  SDHCI's ADMA" + NL +
        "     * accesses carry MemTxAttrs.memory, which QEMU rejects for non-RAM" + NL +
        "     * regions; the machine clears it for such a window only.  NULL keeps" + NL +
        "     * the stock attributes." + NL +
        "     */" + NL +
        "    bool (*dma_window)(void *opaque, uint64_t addr, uint32_t len);" + NL,
    ),
]

SDHCI_EDITS = [
    (
        "#define BLOCK_SIZE_MASK (4 * KiB - 1)" + NL,
        "#define BLOCK_SIZE_MASK (4 * KiB - 1)" + NL + NL +
        "/*" + NL +
        " * Virtual-time bound for a card-bound ADMA descriptor whose producer has" + NL +
        " * not filled the crypt window yet.  The normal path is one 100 ns retry." + NL +
        " */" + NL +
        "#define SDHC_DMA_READY_TIMEOUT_NS (10 * SCALE_MS)" + NL,
    ),
    (
        "    const MemTxAttrs attrs = { .memory = true };" + NL,
        "    MemTxAttrs attrs = { .memory = true };" + NL,
    ),
    (
        "    s->data_count = 0;" + NL +
        "    s->stopped_state = sdhc_not_stopped;" + NL,
        "    s->data_count = 0;" + NL +
        "    s->stopped_state = sdhc_not_stopped;" + NL +
        "    s->dma_ready_deadline_ns = 0;" + NL,
    ),
    (
        "    s->errintsts = 0;" + NL +
        "    s->acmd12errsts = 0;" + NL,
        "    s->errintsts = 0;" + NL +
        "    s->acmd12errsts = 0;" + NL +
        "    s->dma_ready_deadline_ns = 0;" + NL,
    ),
    (
        "static void sdhci_end_transfer(SDHCIState *s)" + NL +
        "{" + NL,
        "static void sdhci_end_transfer(SDHCIState *s)" + NL +
        "{" + NL +
        "    s->dma_ready_deadline_ns = 0;" + NL,
    ),
    (
        "                    res = dma_memory_write(s->dma_as, dscr.addr," + NL +
        "                                           &s->fifo_buffer[begin]," + NL +
        "                                           s->data_count - begin," + NL +
        "                                           attrs);" + NL,
        "                    attrs = sdhci_dma_attrs(s, dscr.addr," + NL +
        "                                             s->data_count - begin);" + NL +
        "                    res = dma_memory_write(s->dma_as, dscr.addr," + NL +
        "                                           &s->fifo_buffer[begin]," + NL +
        "                                           s->data_count - begin," + NL +
        "                                           attrs);" + NL,
    ),
    (
        "/* Advanced DMA data transfer */" + NL + NL +
        "static void sdhci_do_adma(SDHCIState *s)" + NL,
        "/* Advanced DMA data transfer */" + NL + NL +
        "/*" + NL +
        " * SDHCI's ADMA accesses are marked MemTxAttrs.memory because the controller" + NL +
        " * DMAs host memory.  QEMU rejects that attribute for a non-RAM window" + NL +
        " * (flatview_access_allowed), so let the machine identify its own window and" + NL +
        " * drop the attribute for those ranges only." + NL +
        " */" + NL +
        "static MemTxAttrs sdhci_dma_attrs(SDHCIState *s, hwaddr addr, uint32_t len)" + NL +
        "{" + NL +
        "    MemTxAttrs attrs = { .memory = true };" + NL + NL +
        "    if (s->dma_window && s->dma_window(s->dma_ready_opaque, addr, len)) {" + NL +
        "        attrs.memory = false;" + NL +
        "    }" + NL +
        "    return attrs;" + NL +
        "}" + NL + NL +
        "static void sdhci_do_adma(SDHCIState *s)" + NL,
    ),
    (
        "                    res = dma_memory_read(s->dma_as, dscr.addr," + NL +
        "                                          &s->fifo_buffer[begin]," + NL +
        "                                          s->data_count - begin," + NL +
        "                                          attrs);" + NL,
        "                    if (s->dma_ready &&" + NL +
        "                        !s->dma_ready(s->dma_ready_opaque, dscr.addr," + NL +
        "                                      s->data_count - begin)) {" + NL +
        "                        /* Retry this element from its start next tick. */" + NL +
        "                        s->data_count = begin;" + NL +
        "                        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);" + NL + NL +
        "                        if (!s->dma_ready_deadline_ns) {" + NL +
        "                            s->dma_ready_deadline_ns =" + NL +
        "                                now + SDHC_DMA_READY_TIMEOUT_NS;" + NL +
        "                            qemu_log_mask(LOG_UNIMP," + NL +
        '                                          "sdhci: DMA source 0x%" HWADDR_PRIx' + NL +
        '                                          " not ready; descriptor deferred\\n",' + NL +
        "                                          (hwaddr)dscr.addr);" + NL +
        "                        } else if (now >= s->dma_ready_deadline_ns) {" + NL +
        "                            qemu_log_mask(LOG_GUEST_ERROR," + NL +
        '                                          "sdhci: DMA source 0x%" HWADDR_PRIx' + NL +
        '                                          " not ready at timeout; ADMA error\\n",' + NL +
        "                                          (hwaddr)dscr.addr);" + NL +
        "                            s->admaerr &= ~SDHC_ADMAERR_STATE_MASK;" + NL +
        "                            s->admaerr |= SDHC_ADMAERR_STATE_ST_TFR;" + NL +
        "                            if (s->errintstsen & SDHC_EISEN_ADMAERR) {" + NL +
        "                                s->errintsts |= SDHC_EIS_ADMAERR;" + NL +
        "                                s->norintsts |= SDHC_NIS_ERR;" + NL +
        "                            }" + NL +
        "                            s->prnsts &= ~(SDHC_DOING_READ |" + NL +
        "                                           SDHC_DOING_WRITE |" + NL +
        "                                           SDHC_DAT_LINE_ACTIVE |" + NL +
        "                                           SDHC_DATA_INHIBIT);" + NL +
        "                            s->dma_ready_deadline_ns = 0;" + NL +
        "                            sdhci_update_irq(s);" + NL +
        "                            return;" + NL +
        "                        }" + NL +
        "                        timer_mod(s->transfer_timer," + NL +
        "                                  now + SDHC_TRANSFER_DELAY);" + NL +
        "                        return;" + NL +
        "                    }" + NL +
        "                    s->dma_ready_deadline_ns = 0;" + NL +
        "                    attrs = sdhci_dma_attrs(s, dscr.addr," + NL +
        "                                             s->data_count - begin);" + NL +
        "                    res = dma_memory_read(s->dma_as, dscr.addr," + NL +
        "                                          &s->fifo_buffer[begin]," + NL +
        "                                          s->data_count - begin," + NL +
        "                                          attrs);" + NL,
    ),
]


def patch(path, edits, mark):
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if mark in text:
        print(path + " already patched")
        return
    for old, new in edits:
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.strip())
        text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8", newline=NL) as handle:
        handle.write(text)
    print(path + " patched")


def main():
    root = sys.argv[1].rstrip("/")
    patch(root + "/include/hw/sd/sdhci.h", HEADER_EDITS, HEADER_MARK)
    patch(root + "/hw/sd/sdhci.c", SDHCI_EDITS, SDHCI_MARK)


if __name__ == "__main__":
    main()
