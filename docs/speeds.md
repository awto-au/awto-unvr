# Interface speeds: rated | board | stock | ours | why the gap

- Ours: read live on woomera 2026-12-13/14 (perf kernel), except CPU/DDR (awto-uboot settings, docs/boot-select.md).
- Stock: `docs/hw-reference/20260816-104601/` (live capture of stock 4.1.37) + docs/boot-select.md.
- `?` = not checked. Throughput of stock is not measured (#422).

| Interface | Rated max | Board allows | Stock | Ours | Why the gap |
|---|---|---|---|---|---|
| CPU (4x A57) | ? | strap 1700 MHz | 1700 MHz | 2000 MHz | 2100 fails with/without WFI, PLL OD, chicken bits (#29); 2000 final |
| DDR | 2400 (parts `-BCRC`; SPD caps at 1866) | 2400 selectable (`ddr_mhz`) | 1866 MT/s | 2133 MT/s | 2400 trains OK ~18/20 (`al_ddr_init=-5` fails), 2133 0/39; boots 20/20 at 2133 (#393) |
| 10G Ethernet (SFP+) | 10 Gbit/s | 10 Gbit/s | 10G SFP, MDIO 2500 kHz; stock optic equalisation (`c_plus_1`=2) gave 34-594 Mbit/s + retransmits (#121) | 10000 Mb/s full | `c_plus_1`=5; 9.40 Gbit/s RX measured; other stock network defects in docs/improvements-over-stock.md |
| 1G Ethernet | 1 Gbit/s | 1 Gbit/s | 100 Mb/s in the capture (cause not established); MDIO 1000 kHz | 1000 Mb/s full | none for ours; ~941 Mbit/s measured |
| External PCIe (ASM1042A xHCI) | Gen2 x1 (5 GT/s) | Gen2 x1 | Gen2 x1 | Gen2 x1 | none; ASM1042A is Gen2 |
| USB (root port, UAS) | 5 Gbit/s | 5 Gbit/s | SuperSpeed 5 Gbit/s (SanDisk stick) | 5 Gbit/s | none; ~393 MiB/s read, ~400 MiB/s write (PCIe x1 bound) |
| SATA (2x 8 TB) | 6 Gbit/s | 6 Gbit/s | AHCI 6 Gbps | 6.0 Gbps | none; LPM policy `min_power_with_partial` (wake latency, not tuned) |
| I2C pld bus (RTC, PCA9575) | ? (DW fast mode 400 kHz) | 400 kHz with SDA hold 300 ns | 100 kHz | 400 kHz | #86 |
| SPI NOR/NAND | ? | 37.5 MHz in DT | 37.5 MHz | 37.5 MHz | not revisited |
| UART console | ? | 115200 | 115200 | 115200 | stock binary fixed at 115200; ours not changed |
| Arch timer | n/a | derived from NB PLL | 58.33 MHz | 66.67 MHz (DT `clock-frequency` 0x03f94092) | follows the DDR retrain to 2133; CNTFRQ register stays at strap value, DT/U-Boot fix it up (#393) |
