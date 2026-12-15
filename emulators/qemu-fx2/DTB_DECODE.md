# CXD90057 device-tree facts used by the sony-fx2 machine

Source blob (authoritative, never guessed):
`firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0800_appli/setting/cxd90057.dtb`
(model "CXD90057", `#address-cells = 2`, `#size-cells = 2`).

| Node | Property | Value |
|------|----------|-------|
| `/memory@400000000` | `reg` | `<0x4 0x0 0x2 0x0>` → base **0x4_0000_0000**, size 8 GiB |
| `/cpus/cpu@0..3` | `compatible` | `arm,cortex-a35` (4 cores) |
| `/cpus/cpu@0..3` | `enable-method` | `spin-table`, `cpu-release-addr = <0x0 0x0>` |
| `/soc/serial@f1000000` | `compatible` | `arm,pl011 arm,primecell` |
| `/soc/serial@f1000000` | `reg` | `<0x0 0xf1000000 0x0 0x1000>` |
| `/soc/serial@f1000000` | `interrupts` | `<0 0xda 4>` → SPI 218 (level-high) → GIC INTID 250 |
| `/interrupt-controller@f13a0000` | `compatible` | `arm,gic-400` (GICv2) |
| `/interrupt-controller@f13a0000` | `reg` | GICD 0xf13a1000/0x1000, GICC 0xf13a2000/0x2000, GICH 0xf13a4000/0x2000, GICV 0xf13a6000/0x2000 |
| `/timer` | `interrupts` | `<1 0xd ..><1 0xe ..><1 0xb ..><1 0xa ..>` → PPI sec(13)/ns-phys(14)/virt(11)/hyp(10) = INTID 29/30/27/26 |
| `/chosen` | `stdout-path` | `serial0:460800n8` (serial0 → serial@f1000000); **no bootargs** |
| other | | `iomem@0xf0000000`, `esram@0xfe000000`, 5× `pcie_*`, `pl022` SPI, dw-i2c, pl330 DMA, DWC3 USB, FEC@0xf10da000, SCU@0xf1388000, SPAcc@0xf7fc0000 |

Kernel `Image` header: text_offset `0x80000`, image_size `0x6af000`,
flags byte `0x0a` (little-endian, 4 KiB pages, "may be placed anywhere").

Decode reproducible with a short Python script or `dtc -I dtb`.
