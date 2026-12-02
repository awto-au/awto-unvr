# DDR config EEPROM 0x57 — full byte map + the from-scratch DDR init recipe (#67)

The 8 KiB 24C64 at I²C `0x57` (Linux `i2c-0`, `i2c-pld` @`0xfd880000`). Every byte of the
device is accounted for. This is the "what" for a from-scratch DDR bring-up; the "how" is
the GPLv2 `al_hal_ddr_init_alpine_v2.c` already in the kernel tree
([uboot-ddr-port.md](uboot-ddr-port.md)).

Companion docs: [ddr-config-reverse.md](ddr-config-reverse.md) (how the format was
reversed), [ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md) (the S2 parser,
byte-exact), [overclock-and-caps.md](overclock-and-caps.md) (the RSA caps blob).

Dump: `docs/nor-reference/ddr-config-eeprom-0x57-8k.bin`
Decoders: `scripts/decode-ddr-records.py` (0x400+), `scripts/decode-eeprom-preload.py` (0x000-0x2e3)
On-box reads: `scripts/read-ddr-bootstrap.py` (PBS strap), `scripts/read-nb-pll.py` (the running DDR PLL)

---

## 1. Dump provenance — two independent paths, byte-identical

| date | path | sha256 |
|---|---|---|
| 2026-08-17 | `scripts/read-ddr-spd.py`, 16-bit `i2ctransfer` over the serial console, 100 kHz | `743408d2…6772fe` |
| 2026-09-04 | `at24` driver → `/sys/bus/i2c/devices/0-0057/eeprom`, 400 kHz bus (post-#86) | `743408d2…6772fe` |

`cmp` clean over all 8192 B. The i2c fix (#86, `snps,no-enable-abort`) and the 4x clock
change did not perturb the read, and the driver path confirms the hand-rolled one.

`dmesg`: `at24 0-0057: 8192 byte 24c64 EEPROM, writable, 32 bytes/write`.

---

## 2. Byte map — 8192 / 8192 B attributed

| range | size | content |
|---|---|---|
| `0x0000-0x000b` | 12 | opening encapsulation marker `36 1c` ×6 |
| `0x000c-0x00d7` | 204 | **17 preload register-write records** (§3) |
| `0x00d8-0x00e3` | 12 | closing encapsulation marker (same pattern) |
| `0x00e4-0x01e3` | 256 | **RSA-2048 modulus** (§6) |
| `0x01e4-0x02e3` | 256 | **RSA-2048 signature** (§6) |
| `0x02e4-0x03ff` | 284 | zero fill |
| `0x0400-0x0406` | 7 | `0xAA` pointer record (§4) |
| `0x0407-0x040a` | 4 | unused (zero) |
| `0x040b-0x040d` | 3 | `0xBB` DRAM-voltage GPIO record — **disabled** |
| `0x040e-0x0423` | 22 | `0xCC` impedance override record (§5) |
| `0x0424-0x043f` | 28 | `0xDD` UART-divisor slot — **absent** (`0xff`/`0x00`) |
| `0x0440-0x053f` | 256 | **JEDEC DDR4 SPD image** (§4) |
| `0x0540-0x05ff` | 192 | zero fill |
| `0x0600-0x1fff` | 6656 | erased (`0xff`) — unused |

Only the first 1.5 KiB is written. Nothing unattributed.

**`0x57` holds DDR + caps config only.** Board identity (sysid, MAC, P/N, host key) lives in
SPI-NOR mtd04, a different device — settles dt-gaps M1.

---

## 3. Preload region `0x000-0x02e3` — previously unattributed, now decoded

Format from al_boot `eeprom_preload_parser` (`FUN_01003230`,
`docs/nor-reference/preboot-alboot-decompiled.c:1857`): walk the device in 12-byte records
with a 2-byte offset; compare each to the 12-byte marker; the closing marker's end is the
RSA blob offset. (Ghidra renders the literal 12 as `AL_I2C_TAR_10BIT_ADDR_SHIFT` — it is a
plain integer, not an I²C field.)

Record = `{value:LE32, addr:LE32, pad:LE32}`.

| # | addr | value | target |
|---|---|---|---|
| 0 | `0x7f896100` | `0x20000000` | **?? not valid MMIO** — see below |
| 1 | `0xfd8b400c` | `0x00000007` | SGPO +0x0c |
| 2 | `0xfd8a8118` | `0x1c000000` | PBS regfile +0x118 (`boot_strap` is +0x110) |
| 3 | `0xfd8a811c` | `0x1c000000` | PBS regfile +0x11c |
| 4 | `0xf00700a4` | `0x00007171` | NB service +0xa4 |
| 5 | `0xfd860c04` | `0x1d4cc00d` | **NB PLL** +0x04 |
| 6 | `0xfd860c00` | `0x8000001b` | **NB PLL** +0x00 — the DDR clock PLL |
| 7 | `0xfd860c20` | `0x000c5003` | NB PLL +0x20 |
| 8 | `0xfd860c20` | `0x000c7003` | NB PLL +0x20 (second write, bit 13 set) |
| 9-16 | `0xfbff4100`..`0x411c` | — | **SRAM DEV_INFO** image (§3a) |

Open items:
- **Record 0's address is not decoded.** `0x7f896100` is not a valid MMIO address; with bit
  31 set it would be `0xff896100`, and masked to `0xfd`-space it is `0xfd896100` — OTP base
  `0xfd896000` + 0x100. Not confirmed; the record may carry a flag in the top bit, or a
  different encoding. `pad = 0xf5` here and `0` in every other record, so record 0 is
  structurally different.
- NB PLL field layout: decoded in §11 (REV1 `al_pll_regs`, GPL HAL).

**Who applies these writes:** not al_boot — `eeprom_preload_parser` only *scans* the records
to locate the closing marker, and never writes the targets. The targets (NB PLL, PBS regfile,
SRAM DEV_INFO) must all be set before al_boot runs, and DEV_INFO must exist before the S2
reads its record base from it, so the applier is the **mask BootROM**. Not provable from the
carved NOR blobs — the BootROM is not in NOR.

### 3a. SRAM DEV_INFO image — confirms the record base by data

Reconstructed from records 9-16, at `SRAM_DEV_INFO_ADDRESS 0xfbff4100`:

```
24 a3 39 ff fd fd ff bf fb ff 00 04 00 00 00 00 00 00 00 00 76 32 73 69 6c 2d 33 39 2d 72 63 31
                                                             v  2  s  i  l  -  3  9  -  r  c  1
```

Field names from GPL U-Boot `board/annapurna-labs/alpine_ubnt/dev_info_layout.h`:

| offset | field | value |
|---|---|---|
| `0x00` | `DEV_INFO_DEV_ID_0` | `0x24` (nonzero) |
| `0x0a`/`0x0b` | `DEV_INFO_EARLY_INIT_ADDR_LSB/MSB` | `0x00`/`0x04` → **`0x0400`** |
| `0x0c` | `DEV_INFO_RSVD` | `0x00` (xmodem_load=0, spi_load=0) |
| `0x14-0x1f` | (ASCII, not in the GPL header) | `v2sil-39-rc1` — silicon/board revision tag |

**The 0x400 record base was previously an assumption (the hardcoded default). It is now
confirmed by data:** `DEV_INFO[0] != 0`, so the S2 takes the base from
`DEV_INFO[0x0a] | DEV_INFO[0x0b]<<8` — which is `0x0400`. Both paths agree, but the
agreement is now observed rather than assumed.

---

## 4. SPD — JEDEC DDR4, both CRCs pass

At `spd_off = 0x0440` on the same device (`0xAA` record: `spd_i2c_addr = 0xff` ⇒ strap
fallback ⇒ `0x57`; `aux_i2c_addr = 0x00` ⇒ `dimms = 1`).

CRC gate: block1 over `0x00-0x7d` = `0xfbbc` (stored `0xfbbc`); block2 over `0x80-0xfd` =
`0x0000` (stored `0x0000`). Both **OK** — genuine JEDEC image.

**Gotcha:** SPD byte 4 bits 3:0 (density code) is **0**. A stock decoder that trusts it
reports 256 Mb. The Annapurna parser ignores it and derives density from row/col/bank/bg
geometry. Decode with `scripts/decode-ddr-records.py`, not `decode-dimms`.

### Organisation

| SPD | field | value |
|---|---|---|
| byte 2 = `0x0c` | `ddr_type` | DDR4 |
| byte 3 = `0x02` | `module_type` | UDIMM (⇒ `rdimm = 0`) |
| byte 12 = `0x02` | `ddr_device` / `ranks` | **x16** / **1 rank** |
| byte 13 = `0x03` | `data_width` / ECC | **64-bit** / **no ECC** |
| byte 4 = `0x40` | bank / bank-group bits | 2 banks bits (4 banks) / 1 bg bit (2 groups) |
| byte 5 = `0x21` | row / col bits | **16 row / 10 col** |
| byte 0x88 | `udimm_addr_mirroring` | 0 |

Derived density = 2^33 bits = **8 Gbit** per device. Matches the photo-confirmed
Samsung K4A8G165WB (`docs/chips/dram-ddr4.md`).

Size = `ranks(1) << (16+10+2+1 = 29) × 8 B` = **4 GiB** ✅ — matches live `DRAM: 4 GiB`,
`free -m` 3879 MiB, and the DT split (3 GiB @0 + 1 GiB @`0x200000000`, the MMIO hole).

### Timings (MTB 125 ps, FTB 1 ps)

| SPD bytes | param | ps |
|---|---|---|
| 0x12/0x7d | tCKAVGmin | 1071 (⇒ SPD caps the part at **1866** MT/s) |
| 0x14-0x17 | CAS support map | `0x000000f8` ⇒ CL {10,11,12,13,14} |
| 0x18/0x7b | tAAmin | 13920 |
| 0x19/0x7a | tRCDmin | 13920 |
| 0x1a/0x79 | tRPmin | 13920 |
| 0x1b/0x1c | tRASmin | 34000 |
| 0x1b/0x1d | tRCmin | 47920 |
| 0x1e/0x1f | tRFC1 | 350000 (8 Gbit JEDEC) |
| 0x20/0x21 | tRFC2 | 260000 |
| 0x22/0x23 | tRFC4 | 160000 |
| 0x24/0x25 | tFAWmin | 30000 |
| 0x26/0x77 | tRRD_S | 5300 |
| 0x27/0x76 | tRRD_L | 6400 |
| 0x28/0x75 | tCCD_L | 5355 |

The K4A8G165WB-**BCRC** marking is a 2400 bin, but **this SPD caps the part at 1866**.

---

## 5. Impedance — `0xCC` record present

`cc 01 | 04 00 07 38 22 | 04 00 07 38 22 | ff × 10`

`dqs_sel = 1` ⇒ `dqs_res = PULL_DOWN_500OHM`, `dqsn_res = PULL_UP_500OHM`.

20-byte table indexed `(dimms-1)*10 + (ranks/dimms-1)*5`; ours (1,1) → index 0 →
`04 00 07 38 22`. The EEPROM stores **human units** — RZQ dividers DRAM-side, ohms PHY-side —
decoded through five tables carved from the S2 blob that match
`enum al_ddr_odt`/`al_ddr_odt_dyn`/`al_ddr_dic`/`al_ddr_phy_odt`/`al_ddr_phy_rout` in the GPL
kernel HAL element-for-element.

| byte | field | EEPROM | decoded | enum |
|---|---|---|---|---|
| +0 | `odt` (RTT_NOM) | `0x04` | RZQ/4 = **60 Ω** | `AL_DDR_ODT_RZQ4` (2) |
| +1 | `odt_dyn` (RTT_WR) | `0x00` | **disabled** | `AL_DDR_ODT_DYN_DIS` (0) |
| +2 | `dic` | `0x07` | RZQ/7 = **34 Ω** | `AL_DDR_DIC_RZQ7` (1) |
| +3 | `phy_odt` | `0x38` | **56 Ω** | 5 |
| +4 | `phy_rout` | `0x22` | **34 Ω** | 8 |

Everything else in `impedance_ctrl` is stage2-hardcoded, not from EEPROM: `rtt_park = DIS`,
`host_initial_vref = 40`, `vrefdq = 25`, `phy_rout_pu = {13,11}`, `phy_rout_pd = {13,13}`,
`phy_pu_odt = {7,7}`, `wr_odt_map = {1,2,0,0}`, `rd_odt_map = {0,0,0,0}` (the `dimms = 1`
defaults).

The shipping stage2 was built with 1-byte enums (`-fshort-enums`) and an older HAL (no
`hv_min`/`hv_max`) — a port against the current header must not assume the struct offsets.

---

## 6. RSA-2048 capabilities blob

`0x00e4` modulus (0x100 B) + `0x01e4` signature (0x100 B), located by the closing marker.

- Read by al_boot `eeprom_preload_parser`, verified by `FUN_01002f38`: SHA-256 the modulus,
  compare against the eFuse hash at OTP `0xfd89608c`-`0xfd8960ac`, then RSA-verify.
- Gates SoC capability flags in preboot only. The `DRAM frequency violation!` /
  `CPU frequency violation!` checks in `stg3_board_init` log and set a flag; **neither
  aborts boot** (the kernel is unsigned).
- Not forgeable — needs Annapurna's private key ([overclock-and-caps.md](overclock-and-caps.md) §3).

[overclock-and-caps.md](overclock-and-caps.md) predicted this object's existence and format
from the decompile but never located it. These are its bytes.

---

## 7. Running frequency — the last open value, now read (and it is not the strap)

The doc set treated `al_bootstrap.ddr_pll_freq` as the running point. **It is not.** The
strap is a reset-time default; the EEPROM preload script (§3, records 5-8) reprograms the
NB PLL before the S2 runs. Read both.

### The strap (reset default)

`scripts/read-ddr-bootstrap.py`, `/dev/mem` at PBS regfile `0xfd8a8000` + `0x110`:

```
boot_strap = 0x0fffdef5
  NB_PLL field (bits 6:4, AL_HAL_BOOTSTRAP_NB_PLL_FREQ_MASK) = 7
  -> al_bootstrap_ddr_pll_freq_get() case 0x7 = 800 MHz    <-- default only, NOT running
```

Decode verified against the GPL HAL source
(`delroth-alpine_hal/drivers/pbs/al_hal_bootstrap.c:192`).

Same register, for the record: `cpu_pll_freq` 1700 MHz, `pll_ref_clk` 100 MHz,
`sb_pll` 3000 MHz, `sb_clk` 500 MHz, `boot_device` SPI(M0), 4 cores. `sb_clk` 500 MHz
matches the DT `sbclk` exactly, so the strap decode itself is sound.

### The NB PLL (running)

`scripts/read-nb-pll.py`, `/dev/mem` at `0xfd860c00` (unclaimed in `/proc/iomem`, so no
conflicting-mapping risk):

```
+0x00 0x8000001b   +0x04 0x1d4cc00d   +0x20 0x000c7003
```

**Byte-identical to what the 0x57 preload script writes** — proving the preload writes are
applied to hardware, and that nothing reprograms the PLL afterwards.

VCO `100 MHz × 28` = 2800 MHz, NB PLL channel 0 divider 3 → **933.33 MHz** → **DDR4-1866**
(field decode §11).

Three independent confirmations of 933.33 MHz:

| source | value |
|---|---|
| NB PLL `setup_0` NFM1 27 → VCO 2800, `ch_pair[0]` DIV0 3 (§11) | 933.333 MHz |
| vendor `live.dts` `nbclk` = `0x37a18808` | 933.333 MHz |
| measured arch timer, `dmesg` "cp15 timer running at 58.33MHz" (= 933.33/16) | 933.333 MHz |

`tCK = 1e9 / (933333333/1000)` = **1071 ps** → `AL_DDR_FREQ_1866`, and the SPD's
`tCKAVGmin` is also 1071 ps: **the board runs the DIMM at exactly its fastest declared
bin.** No `ddr_freq_change_according_to_spd` downshift, and no SPD headroom.

Through the S2's own functions at tCK 1071:

- `ddr_cl_solve` (`FUN_f2200ed8`) = ceil(tAA/tCK) then scan up the CAS mask
  → ceil(13920/1071) = 13, in the mask → **CL = 13**.
- `ddr4_cwl_from_tck` (`FUN_f2200e74`) is a descending tCK ladder — Ghidra renders the
  return values as `AL_I2C_*` symbols, they are plain integers:

  | tCK ≥ | CWL | ≈ MT/s |
  |---|---|---|
  | 1250 | 9 | 1600 |
  | 1070 | **10** | 1866 |
  | 935 | 11 | 2133 |
  | 833 | 12 | 2400 |
  | 750 | 14 | 2667 |
  | 681 | 16 | 2933 |

  tCK = 1071 → **CWL = 10**. (JEDEC DDR4-1866 CWL is 10 — the ladder matches the standard.)

Timings in clocks at tCK 1071:

| param | ps | clk |
|---|---|---|
| tRCD | 13920 | 13 |
| tRP | 13920 | 13 |
| tRAS | 34000 | 32 |
| tRC | 47920 | 45 |
| tFAW | 30000 | 29 |
| tRRD_S | 5300 | 5 |
| tRRD_L | 6400 | 6 |
| tCCD_L | 5355 | 5 |

This **confirms** the DDR4-1866 CL13 CWL10 already in
[ddr-config-reverse.md](ddr-config-reverse.md) and
[ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md), which computed it from the SPD cap
alone. The cap and the running point coincide here — but only by coincidence, and reading
the strap alone would have given the wrong answer (1600 CL12).

**Headroom:** the parts are marked `-BCRC` (a 2400 bin) but the SPD declares 1866 as the
maximum, and the board already runs there. Going faster means overriding the SPD as well as
the PLL, and the caps gate logs `DRAM frequency violation!` without blocking (#29).

## 8. `al_ddr_init_cfg` for ea16 — the from-scratch recipe

Everything a standalone SPL needs. Feed to `al_ddr_init()` from the GPLv2
`al_hal_ddr_init_alpine_v2.c`.

```
ddr_cfg   nb 0xf0070000, ctrl 0xf0080000, phy 0xf0088000, rev V2 (0x120120)

org       ddr_type            = AL_DDR_TYPE_DDR4
          ddr_device          = AL_DDR_DEVICE_X16
          data_width          = AL_DDR_DATA_WIDTH_64_BITS
          ranks               = 1
          dimms               = 1
          rdimm               = 0
          udimm_addr_mirroring= 0
          ecc_is_supported    = 0

tmg       ref_clk_freq_mhz    = 933          <- NB PLL ch0 kHz*1000 / 1e6 (S2 convention, §7)
          ddr_freq            = AL_DDR_FREQ_1866
          cl                  = 13
          cwl                 = 10
          al                  = 0
          t_ras_min_ps        = 34000
          t_rc_ps             = 47920
          t_rcd_ps            = 13920
          t_rp_ps             = 13920
          t_rrd_ps            = 6400        (tRRD_L)
          t_rrd_s_ps          = 5300
          t_ccd_ps            = 5355        (tCCD_L)
          t_faw_ps            = 30000
          t_rfc_min_ps        = 350000
          t_rfc2_ps           = 260000
          t_rfc4_ps           = 160000

addrmap   col  -> sys bits 7..13
          bank -> sys bits 17,18
          bg   -> sys bit 6
          row  -> sys bits 14,15,16,19..31
          cs   -> NC (single rank)

impedance dic = RZQ7 (34 Ω)      odt = RZQ4 (60 Ω)      odt_dyn = DIS
          rtt_park = DIS         host_initial_vref = 40  vrefdq = 25
          phy_rout = 34 Ω        phy_odt = 56 Ω
          phy_rout_pu = {13,11}  phy_rout_pd = {13,13}   phy_pu_odt = {7,7}
          wr_odt_map = {1,2,0,0} rd_odt_map = {0,0,0,0}
          dqs_res  = PULL_DOWN_500OHM
          dqsn_res = PULL_UP_500OHM

misc      training_en = 1, phy_dll_en = 1, ecc_is_enabled = 0,
          crc/parity/ocpar/dbi = 0
perf      header suggested defaults
calc      leave zeroed (HAL fills)
```

Then publish the handoff the downstream stages read:
`shared_parameters { u32 magic = 0x31415926; u64 ddr_size = 0x100000000; }` at SRAM
`0xfbff4150` (+0x04 is Annapurna's retry count, an extension over the GPL struct).

### Two ways to build it

1. **Replay the constants above.** Simplest. Valid only for this unit at this strap.
2. **Re-derive at runtime**, the way stock does — read `0x57`, parse the records + SPD, read
   the strap. Survives a board/DRAM respin. This is the portable option and every step of it
   is now byte-documented in this doc.

Also required, and *not* in this EEPROM:
- The **NB PLL setup** (§3 records 5-8) — this is what actually sets the DDR rate, and the
  strap does not. Values captured, live-verified identical, fields decoded (§11).
- The **DRAM remap** (`al_addr_map_dram_remap_set`) for the 3 GiB + 1 GiB split around the
  MMIO hole. al_boot's job, not the DDR HAL's.
- Nothing from the `0xBB` GPIO record (disabled) or `0xDD` UART record (absent).

---

## 9. What remains open

| item | impact |
|---|---|
| Preload record 0 address `0x7f896100` | one write of 17; the other 16 decode cleanly and are live-verified |
| NB PLL `ch_pair[0]` DIV1 consumer (233.33 MHz) | §11: field layout decoded; which block channel 1 clocks is not sourced. Moves with any VCO change (#393) |
| Live `al_ddr_cfg_init` readback cross-check | the `tmg`/`org`/`impedance` above are EEPROM-derived. Reading MR0/1/2/5/6 + MSTR/ADDRMAP off the trained controller would confirm them independently. `0xf0080000` is claimed by `al_mc_edac`, so a raw `/dev/mem` map risks the conflicting-mapping crash seen before — do it from U-Boot, or via a kprobe on the driver's own pointer |

None of these blocks the SPL: option 1 (replay) needs only what is in §8.

---

## 10. Corrections this work makes to the existing docs

- **The strap is not the running DDR frequency.** `docs/ddr-config-reverse.md` §7 and
  `docs/preboot-decompile.md` list `al_bootstrap.ddr_pll_freq` as the one open value that
  would pin the running point. Reading it gives **800 MHz (DDR4-1600)**, which is wrong —
  the EEPROM preload script reprograms the NB PLL to **933.33 MHz** before the S2 runs.
  Reading the strap alone would have produced a CL12/CWL9 config that does not match the
  hardware. Read `0xfd860c00`, not the strap.
- **The DDR4-1866 CL13 CWL10 already in the docs is confirmed**, now from the PLL and the
  measured timer rather than from the SPD cap alone.
- **`docs/overclock-and-caps.md` §2 says the strap NB_PLL field is `0x4`** (933.33 MHz).
  The live field is **`0x7`** (800 MHz). The doc's *frequency* is right and its *strap value*
  is wrong — it was back-derived from the DT rather than read. The strap table itself
  (`al_bootstrap_ddr_pll_freq_get`) is correct; it just is not what is in force.
  Consequence for #29: overclocking is a **PLL** change, not a strap change — which is
  better news, since the strap was described there as OTP/irreversible.
- **The 0x400 record base is now data-confirmed**, not the hardcoded default being assumed
  (§3a).
- **The preload region and RSA blob are located.** `docs/overclock-and-caps.md` §3 described
  the caps object's format from the decompile but never found its bytes; they are at
  `0x00e4`/`0x01e4` (§6).

---

## 11. NB PLL decode + 2133 / 2400 values (#393)

Decided: SRAM-stage retrain first ([uboot-ddr-port.md](uboot-ddr-port.md) §6b). The EEPROM
is written last or never. The values below serve both paths. HAL paths are under
`tmp/refs/delroth-alpine_hal/` (byte-identical copy in the UBNT GPL kernel).

### Field layout — REV1 `struct al_pll_regs`

- Base: `AL_PLL_BASE(AL_PLL_NB)` = `AL_SB_RING_BASE + 0xb00 + 1*0x100` = `0xfd860c00`
  (`platform/alpine_v2/include/al_hal_iomap.h:159,318,321`).
- Revision: REV1.
  - Live `status_7` (+0x1c) = `0xc0000704`. REVISION_ID [19:16] = 0 (`drivers/ring/al_hal_pll_regs.h:254`).
  - PLL_LOCK and DIV_LOCK set, FSM state 7.
  - Alpine V2 compiles only the V1 tables (`al_hal_pll_map.h:68`, `al_hal_pll.c:172`).
- `setup_0` (+0x00): NFM1 [12:0], NRM1 [21:16], ODM1 [27:24], RELOCK bit 31
  (`al_hal_pll_regs.h:118-142`). Out = `ref × (NF+1) / ((NR+1)(OD+1))` (`al_hal_pll.c:865-886`).
- `setup_1` (+0x04): BWADJM1 [11:0], CORE_RESET_EXTEND [14:12], LOCK_USE_NR bit 15,
  LOCK_COUNT_MAX [31:16] (`al_hal_pll_regs.h:146-158`).
- `ch_pair[0].cfg` (+0x20): channel 0 in the low half, channel 1 in the high half (`al_hal_pll_regs.h:271-297`).
  - DIV0 [10:0], HALF b11, RELOCK_REQUEST b12, LAST_IN_SERIES b13, RESET_MASK b14, REF_CLK_BYPASS b15.
  - DIV1 and its flags: the same layout at [31:16].
  - Channel freq = PLL out / DIV (`al_hal_pll.c:563-565`).
- Channel 0 = DDR clock: `ddr_pll_freq = NB PLL ch0` (UBNT GPL U-Boot
  `board/annapurna-labs/common/al_board.c:48-68`; HAL `services/bootstrap/al_bootstrap.c:59-79`).
- Live dump 2026-12-02 (`scripts/read-nb-pll.py`, read-only):
  - `+0x08 0x01000400`, `+0x0c 0x04000010`, `+0x10 0x0201e847`.
  - `+0x18 0x00000200` (ENSAT, no BYPASS).
  - `+0x24..+0x3c` all 0 (channels 2-15 off). The window aliases every 0x40.

### Current values decoded

| reg | value | fields | meaning |
|---|---|---|---|
| `setup_0` | `0x8000001b` | NFM1 27, NRM1 0, ODM1 0, RELOCK | VCO 2800 MHz = `AL_PLL_FREQ_2800_000 {27,0,0,13}` (`al_hal_pll_map.h:105`) |
| `setup_1` | `0x1d4cc00d` | BWADJM1 13, CORE_RESET_EXT 4, LOCK_USE_NR 1, LOCK_COUNT_MAX 0x1d4c | bwadj = the table value for nf 27 |
| `ch_pair[0]` 1st | `0x000c5003` | DIV0 3, RELOCK_REQ, RESET_MASK; DIV1 12 | ch0 = 933.33 MHz, ch1 = 233.33 MHz |
| `ch_pair[0]` 2nd | `0x000c7003` | + LAST_IN_SERIES | applies the divider change |

- Write order follows the vendor HAL:
  - `al_pll_freq_set_v1` (`al_hal_pll.c:294-322`).
  - Then `al_pll_channel_div_set` with reset=0, apply=1 (`al_hal_pll.c:584-663`).
- The stock S2 does the same in code: `ddr_freq_change_according_to_spd`
  (`docs/nor-reference/preboot-s2-decompiled.c:677-681`).
  - Calls: `al_pll_init(0xfd860c00)`, `al_pll_freq_set(enum)`, `al_pll_channel_div_set(ch0, div, 0, 0, apply=1)`.
  - Its ladder (`:651-675`, literals at S2 `0xf22007dc..0xf22007e8`): 933.33 = enum 0x1e ÷3,
    666.67 = 0x11 ÷3, 800 = 3 ÷1, 533.33 = 1 ÷1.
  - The S2's enum is older than the GPL header. Inferred: it is the sorted union of the V1
    tables (NA, 533.333, 666.666, 800, 916.666, 933.333, 1000, 1062.5, 1200, 1250, 1500, …).
  - Under that reading: 1→533.333, 3→800, 0x11→2000, 0x1e→2800, so all four ladder rows hold
    (2800/3, 2000/3). No older header is on hand to confirm it.
- Correction: the "{ref1,pre2,post28,out6}" in `docs/overclock-and-caps.md` §2 is wrong for this SoC.
  - It is the REV2/V3 table row (`al_hal_pll_map.h:163`), compiled out on Alpine V2.
  - The real setup is REV1 NF 28, ch0 ÷3.

### New rates — vendor V1 table + ch0 divider (the S2 method)

| rate | VCO (table row) | `+0x04` | `+0x00` | `+0x20` 1st / 2nd | ch0 MHz | ch1 MHz (DIV1 12) |
|---|---|---|---|---|---|---|
| 1866 (now) | 2800 `{27,0,0,13}` `:105` | `0x1d4cc00d` | `0x8000001b` | `0x000c5003` / `0x000c7003` | 933.33 | 233.33 |
| **2133** | 3200 `{31,0,0,15}` `:107` | `0x1d4cc00f` | `0x8000001f` | `0x000c5003` / `0x000c7003` | 1066.67 | 266.67 |
| **2400** | 2400 `{23,0,0,11}` `:101` | `0x1d4cc00b` | `0x80000017` | `0x000c5002` / `0x000c7002` | 1200.00 | 200.00 |

- `setup_1` upper bits are kept from the live value. Only BWADJM1 changes (= the table bwadj).
- 3200 is the top of the 100 MHz V1 table. 3600/3 = 1200 would be off-table, so 2400 uses VCO 2400 ÷2.
- Alt 2400: table row `AL_PLL_FREQ_1200_000 {23,0,1,11}` (`:91`, OD=2) with DIV0 1. Same VCO;
  the stock-shaped ÷2 is preferred.
- **Unknown:** what ch1 (DIV1) clocks.
  - Keeping DIV1 12 moves it +14 % (2133) / −14 % (2400).
  - DIV1 14 (228.57) / 10 (240.0) would keep it within 3 %. No source picks between them.
- NB clock = ch0: al_boot divides ch0 by 16 for the system counter (below).
  - The NB fabric, CCU, GIC and DDR controller move with it.
  - SB peripherals (UART, PCIe/SATA/eth/USB) run from `sb_clk` (SB PLL, strap: 500 MHz).
  - Not proven per-block.

### SPD patch (EEPROM path only; the SRAM stage feeds `tmg` directly)

- Source: Samsung K4A8G165WB datasheet Rev 1.6
  (`/vendors/samsung/sources/k4a8g165wb-datasheet/DS_K4A8G165WB_BC_I.pdf`):
  - T1 p.4: `-BCRC` = DDR4-2400 17-17-17. T2 p.4: speed-bin summary.
  - T33 p.33: DDR4-2133. T34 p.34: DDR4-2400.
  - T53 p.57: timing parameters (x16 = 2 KB page).
- Encoding: MTB 125 ps, signed FTB 1 ps, `MTB = floor(ps/125)` (same convention as the stock image).
- CRC = `jedec_crc16` over SPD `0x00-0x7d`.

| SPD byte (EEPROM addr) | field | stock 1866 | 2133 | 2400 | source |
|---|---|---|---|---|---|
| 0x12 (0x452) / 0x7d (0x4bd) | tCKAVGmin | 08/47 = 1071 | 07/3f = 938 | 06/53 = 833 | T2 |
| 0x14-0x17 (0x454) | CAS mask | f8 00 00 00 = CL10-14 | f8 0f 00 00 = CL10-18 | same | T34 "Supported CL 10-18" |
| 0x18/0x7b, 0x19/0x7a, 0x1a/0x79 | tAA / tRCD / tRP | 6f/2d = 13920 | 71/23 = 14160 | same | T34 |
| 0x1b, 0x1c (0x45b) | tRAS | 11, 10 = 34000 | 11, 00 = 32000 | same | T34 |
| 0x1d (0x45d) / 0x78 | tRC | 7f/2d = 47920 | 71/23 = 46160 | same | T34 |
| 0x28 (0x468) / 0x75 | tCCD_L | 2a/69 = 5355 | 2d/00 = 5625 | 28/00 = 5000 | T53 |
| 0x7e-0x7f (0x4be) | CRC block 1 | `0xfbbc` | **`0xcedb`** | **`0x413c`** | computed |

- Already the 2 KB-page values for 2133/2400 (T53), unchanged:
  - tFAW 30000, tRRD_S 5300, tRRD_L 6400.
  - tRFC1/2/4 350000/260000/160000.
- Block-2 CRC stays `0x0000` (block untouched).
- Both images use the part's own 2400-bin tAA, 14.16 ns. S2 `ddr_cl_solve` = ceil(tAA/tCK)
  → CL16 @2133, CL17 @2400. CL15 @2133 is "optional" in T34 and needs tAA 13.75 ns.
- The S2 accepts the PLL rate only if SPD tCKmin ≤ tCK; otherwise it downshifts the PLL
  ([ddr-config-reverse.md](ddr-config-reverse.md) §2a). The EEPROM path must change PLL and SPD together.
- The preload records (`0x00c-0x0d7`) are outside the RSA-signed caps object (`0x0e4`, §6).
  Whether anything checks them is not established.
- Computed with a scratch script against `docs/nor-reference/ddr-config-eeprom-0x57-8k.bin`
  (sha256 `743408d2…6772fe`). The stock CRC recomputes to the stored `0xfbbc`.

### `tmg` for `al_ddr_init` (SRAM-stage path)

- `ref_clk_freq_mhz` = NB ch0 MHz as an integer: the S2 sets `ddr_pll_freq/1e6`
  ([ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md) row 2).
- nCK below = HAL `al_ddr_ps_to_ck_rnd_up` (`ddr/src/al_hal_ddr_init_alpine_v2.c:5231`).

| field | 2133 | 2400 |
|---|---|---|
| `ref_clk_freq_mhz` | 1066 | 1200 |
| `ddr_freq` | `AL_DDR_FREQ_2133` | `AL_DDR_FREQ_2400` |
| `cl` / `cwl` / `al` | 16 / 11 / 0 | 17 / 12 / 0 |
| `t_rcd_ps` / `t_rp_ps` | 14160 (16 nCK) | 14160 (17) |
| `t_ras_min_ps` | 32000 (35) | 32000 (39) |
| `t_rc_ps` | 46160 (50) | 46160 (56) |
| `t_faw_ps` | 30000 (32) | 30000 (36) |
| `t_rrd_ps` (tRRD_L) / `t_rrd_s_ps` | 6400 (7) / 5300 (6) | 6400 (8) / 5300 (7) |
| `t_ccd_ps` (tCCD_L) | 5625 (6) | 5000 (6) |
| `t_rfc_min_ps` / `t_rfc2_ps` / `t_rfc4_ps` | 350000 / 260000 / 160000 | same |

- CWL comes from the S2 `ddr4_cwl_from_tck` ladder (§7): tCK 938 → 11, 833 → 12.
  These are the lowest JEDEC CWL per bin (datasheet p.4: 11,14 @2133; 12,16 @2400).
- tWR / tWTR / tRTP are hardcoded for DDR4 in the HAL (15 / 7.5 / 7.5 ns, `:1134-1169`), not in `tmg`.
  tWR → 16 nCK @1066, 18 @1200.
- 1067 instead of 1066 adds one nCK to tWR and tCCD_L (more conservative). 1066 matches the
  stock S2 convention and is exact at tCK 937.5 ps.
- `org`, `addrmap`, `impedance_ctrl`, `misc`: unchanged from §8.
- Live 1866 MRs (`ddr info`, #80): MR0 `0x0421` = CL13 WR14, MR2 `0x0008` = CWL10,
  MR6 `0x0419` = tCCD_L 5 nCK. Repeat the same readback after a retrain.

### Arch timer coupling

- al_boot sets CNTFRQ from the running PLL.
  - `FUN_0102f320` reads NB ch0 and computes `ddr_pll_freq >> 4`.
  - It writes that to CNTFRQ (`mcr p15`, `FUN_0102f0ec`) and to NB `system_counter.cnt_base_freq`
    (+0x1004) (`docs/nor-reference/preboot-alboot-decompiled.c:24491-24513`).
  - Its AArch64 EL3 agent then copies `cnt_base_freq` → `cntfrq_el0` on each CPU
    (`preboot-alboot-a64agent-decompiled.c:327-328,2928`).
  - Check: 933333 kHz × 1000 >> 4 = 58333312, the live DT / dmesg value.
- Counter tick = NB clock / (1 + `cnt_control.SCALE`) (`al_hal_nb_regs_v1_v2.h:1490-1496`).
  Stock U-Boot fixes up the DT timer `clock-frequency` with the same formula
  (UBNT GPL `board/annapurna-labs/alpine_ubnt/board.c:1822-1828`).
- Our DTs set no timer frequency (`dts/alpine-v2.dtsi:93-99`,
  `uboot-port/arch/dts/awto-alpine-v2-unvr-uboot.dts:64-68`). Linux and U-Boot read `CNTFRQ_EL0`.
  awto-uboot sets no `COUNTER_FREQUENCY`.
- New CNTFRQ: 2133 → 1066666000 >> 4 = **66666625 Hz**; 2400 → **75000000 Hz**.
- **EEPROM path:** nothing in our tree changes. al_boot re-derives CNTFRQ from the PLL at boot.
- **In-session SRAM path:** CNTFRQ stays 58333312 while the counter ticks 14 % / 29 % faster.
  - awto-uboot and Linux run at EL2 ([boot-select.md](boot-select.md)). CNTFRQ_EL0 is writable
    only at the highest EL, so they cannot fix it.
  - The SRAM stage must time its delays from the new tick rate, not CNTFRQ.
  - A boot after the retrain needs `clock-frequency` on the `arm,armv8-timer` node (the stock
    fixup above). Without it, all timekeeping runs fast.

### 0x57 EEPROM — physical part (SOIC-clip recovery)

- **U5, Atmel AT24C64** (`ATMLH / 64DM CN / 2002 7P6`), **SOIC-8**, by the SoC edge
  ([components.md](components.md) row U5, photo `docs/photos/20260816_225217.jpg`).
- Test pads TP9, TP10, TP18-TP20, TP47, TP250 are nearby (components.md test-point table).
- Matches the driver: `at24 0-0057: 8192 byte 24c64 EEPROM, writable` (§1).
- Not checked:
  - A2-A0 strapping (0x57 needs 111).
  - The WP pin.
  - That U5 is the only 24C64. U6 (SOIC-8, illegible) is unread.
- Clip use: the bus is shared with the SoC (i2c-pld), so read with the board unpowered and the
  clip supplying VCC. Whether that back-powers other parts on the rail is unknown.

### Still unknown

- The NB PLL ch1 consumer (233.33 MHz now).
- Whether the BootROM integrity-checks the preload records (`0x00c-0x0d7`).
- `tmp/refs` holds no other Alpine V2 board EEPROM dump or preload script.
  CCR2004 is Alpine V3: REV2/3 PLL, other tables.
- Real margins at 2133/2400 need the SRAM-stage BIST.
