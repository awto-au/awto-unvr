# DDR bring-up port — Annapurna HAL → U-Boot SPL (AL-324 / Alpine V2)

Goal: from-reset standalone U-Boot SPL initialises DDR4 without the proprietary preboot.
Unblocks "standalone replace stock U-Boot" (target 2, `uboot-port-plan.md` §5) and #29
DRAM-overclock (BIST/margins).

Marks: ✅ confirmed this session · ⚠ needs on-device test · 📄 from source.

Key insight (CONFIRMED ✅): the DDR init is **open, not to be reversed**. Two byte-identical
GPLv2 copies of the Annapurna DDR HAL exist:
- `/mnt/2tb/unvr-port-refs/delroth-alpine_hal/ddr/` (the RE drop).
- `tmp/refs/urnvr-kernel-4.19.152/drivers/soc/alpine/HAL/ddr/` (ships in the
  **Ubiquiti GPL kernel**).
- `diff -q` on `al_hal_ddr_init_alpine_v2.c` (5608 lines each) → **IDENTICAL**. The delroth
  copy is the same source Ubiquiti already publishes under GPLv2. Use the **kernel-tree
  copy** as the license-clean origin (§License).

The HAL is the "how" (generic training/BIST). The **"what" — OUR board's DDR config** (speed
bin, CL/tRCD/tRP, addrmap, ranks, impedance) — was the only missing piece and is now
**RESOLVED (#67)**: decoded from the live `0x57` EEPROM through the Annapurna S2 algorithm →
full `al_ddr_init_cfg` for ea16 (**DDR4-1866 CL13, 4 GiB, ×16, 1 rank**, impedance from the
`0xCC` block). See [ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md) (byte-exact +
drop-in portable C). **Fully closed 2026-09-04 (#67)**: the running frequency is read live
from the NB PLL (`0xfd860c00` = 933.33 MHz ⇒ DDR4-1866, CL13, CWL10), *not* from the boot
strap — the strap reads 800 MHz and is only the reset default, overridden by the EEPROM's
preload script. Drop-in `al_ddr_init_cfg` + full 8 KiB byte map:
[ddr-eeprom-0x57.md](ddr-eeprom-0x57.md).

---

## 1. HAL entry point + call graph

Top-level: `al_ddr_init(struct al_ddr_init_cfg *cfg)` —
`delroth-alpine_hal/ddr/src/al_hal_ddr_init_alpine_v2.c:5552`.
Prototype + config struct in `ddr/include/al_hal_ddr_init.h:870` / `:844`.

Call graph (`al_hal_ddr_init_alpine_v2.c`):

```
al_ddr_init(cfg)                                    :5552
├─ al_ddr_init_print_params(cfg)                    :719   (dump)
├─ al_ddr_reset(cfg)                                        (assert ctrl/PHY reset)
├─ al_ddr_active_byte_lanes_mark(cfg)               :5562  (fills cfg->calc.active_byte_lanes; ECC lane)
├─ al_ddr_ctrl_cfg(cfg)                             :5566  (uMCTL2 regs: MSTR/timing/addrmap/perf/ECC/MRs)
├─ al_ddr_phy_init(cfg)                             :3407  (PUB PHY regs: PGCR/PTR/DTPR/impedance/VREF)
├─ al_ddr_phy_unused_dq_pd(cfg)                     :5575  (power down unused DQ)
├─ al_ddr_unit_reset_release(cfg)                   :5580
├─ al_ddr_ctrl_dfi_init(cfg)                        :5584  (DFI handshake ctrl↔PHY)
├─ if cfg->misc.training_en:
│    al_ddr_phy_training(cfg)                       :4656  ── the training sequence ──
│      └─ al_ddr_phy_training_step[_ext](...)       :4202/:4187  (per-step PIR trigger + poll)
│           steps: ZQ cal, DDL, write-leveling (WL),
│           read DQS gate (DQSGATE/QSTRN), WLADJ (wla_wa :4282),
│           read-data-eye (RDEYE), write-data-eye (WREYE), VREF train
│      └─ al_ddr_phy_training_failure_print(cfg)    :5388  (on error: which octet/step)
├─ al_ddr_phy_run(cfg)                              :5595  (release PHY to mission mode)
└─ al_ddr_ctrl_run(cfg)                             :5600  (controller to normal op)
```

Returns 0 on success, <0 on any step failure. Single-shot, no board callbacks — everything
comes from `cfg`.

## 2. Config struct — fields to fill (`al_hal_ddr_init.h:844`)

`struct al_ddr_init_cfg` members:

| member | struct@line | source of value | our value |
|---|---|---|---|
| `ddr_cfg` | `al_ddr_cfg` `al_hal_ddr.h:1692` | register bases + rev + channel | §4 |
| `org` | `:165` | SPD + topology | §3 |
| `addrmap` | `al_hal_ddr.h:656` | derived from density/width/ranks | §3 |
| `tmg` | `:453` | SPD speed bin + JEDEC DDR4 table | §3 |
| `impedance_ctrl` | `:234` | **board-specific** (ODT/DIC/RTT/VREF/ROUT) | ⚠ §3 |
| `misc` | `:357` | ECC/training/CRC/parity/DBI enables | §3 |
| `perf` | `:601` (optional) | suggested-value defaults in header | defaults |
| `calc` | `:814` | **filled by HAL**, leave zeroed | — |

`org` (memory organisation, `:165`): `data_width` (32/64), `ranks` (1/2/4), `cids`, `dimms`,
`rdimm`, `udimm_addr_mirroring`, `ecc_is_supported`, and V2+: `ddr_type` (DDR3/DDR4),
`ddr_device` (x4/x8/**x16**), `dq_rank_swap_enabled`, `dq_nibble_map[16]`, `cb_nibble_map[2]`.

`tmg` (timing, `:453`): `ref_clk_freq_mhz`, `ddr_freq` (enum `al_ddr_freq` 800…3200 `:69`),
`t_faw_ps`, `t_ras_min_ps`, `t_rc_ps`, `t_rcd_ps`, `t_rrd_ps`, `t_rp_ps`, `t_rfc_min_ps`,
`t_rfc2_ps`, `t_rfc4_ps`, `t_ccd_ps`, `t_rrd_s_ps`, `cl`, `cwl`, `al`. (DDR3-only fields
`t_wtr/t_rtp/t_wr` unused for DDR4.) HAL computes MR0..MR6 + nCK values into `calc`.

`addrmap` (`al_hal_ddr.h:656`): per-bit sysaddr→{col,bank,bg,row,cs,cid} index tables +
`swap_14_16_with_17_19` + optional XOR masks. Worked DDR4 examples in the header comment
`al_hal_ddr.h:587-655`. For x16 / 8Gb / 2-rank the mapping follows the density.

`impedance_ctrl` (`:234`, **the least-recoverable block, all board-specific**): `dic`, `odt`,
`odt_dyn`, `rtt_park`, `host_initial_vref`, `vrefdq`, `hv_min/hv_max`, `phy_rout_pu/pd[2]`,
`phy_pu_odt[2]`, `wr_odt_map[4]`, `rd_odt_map[4]`, `phy_rout[2]`, `phy_odt[2]`. Not in SPD —
must be read back from the **live trained controller/PHY** (see §Params confidence).

`misc` (`:357`): `ecc_is_enabled`, `ecc_scrub_dis`, `training_en=1`, `phy_dll_en=1`,
`crc_enabled`, `parity_enabled`, `ocpar_enabled`, `read_dbi_enabled`, `write_dbi_enabled`.

## 3. OUR board DDR params (the "what")

DRAM = **Samsung K4A8G165WB-BCRC ×4** (`docs/chips/dram-ddr4.md`), 8 Gb ×16 DDR4, soldered,
**no DIMM** (point-to-point, `rdimm=0`, `dimms=1` logical, `udimm_addr_mirroring=0`).

Decoded from part number (📄, needs SPD/live cross-check ⚠):

| param | value | source | conf |
|---|---|---|---|
| type | DDR4 | marking + live `DRAM: 4 GiB` | ✅ |
| device width | ×16 (`AL_DDR_DEVICE_X16`) | K4A8G**16**5 marking | ✅ |
| density/die | 8 Gb per device | K4A**8G** marking | ✅ |
| total | 4 GiB = 4×8Gb | live U-Boot | ✅ |
| speed bin | **DDR4-2400, CL17 (17-17-17)** | `-BCRC` Samsung suffix → 2400@0.833ns | 📄 needs confirm ⚠ |
| ranks | 2 (2 banks in live.dts: 3 GiB@0 + 1 GiB@0x200000000) | live.dts | ⚠ (may be 2× single-rank on 32-bit sub-buses) |
| data width | 64-bit (4×16) | 4 devices ×16 | 📄 ⚠ |
| ECC | **none** (no 9th/ECC device; ×16 parts) | BOM = 4 devices only | 📄 ⚠ (`ecc_is_supported=0`) |
| run frequency | ≤ 2400; actual set by AL-324 bootstrap ref-clk | read live MR / ctrl regs | ⚠ NEEDS TEST |

Two-bank split (DRAM0 3 GiB @0, DRAM1 1 GiB @0x200000000) is the **DDR remap / hole** for the
1 GiB PCIe/MMIO window at 3–4 GiB, NOT two independent controllers — single `alpine-mc`
@0xf0080000. `al_addr_map_dram_remap_set` (preboot `FUN_0102383c`, `preboot-decompile.md`)
programs it.

Timing PS values (DDR4-2400, JEDEC, tCK=833ps) — to VERIFY against SPD (`al_hal_ddr_jedec_ddr4.h`
has the JEDEC constants the HAL cross-checks):
- CL=17, CWL=16(2400), tRCD=tRP=17nCK≈14.16ns, tRAS≈32ns, tRC≈46.16ns, tRFC1(8Gb)=350ns,
  tFAW≈21ns(x16), tRRD_S/L, tCCD_L per DDR4-2400. **These are placeholders — the SPD read is
  authoritative.**

### Param sources, in confidence order
1. **SPD EEPROM @ I²C 0x57 (PRIMARY, authoritative for `org`/`tmg`/`addrmap`)** ✅ readable
   live — Annapurna `stage2_loader` reads it (`dram-ddr4.md:6`). DDR4 SPD (SPD5, JEDEC 4.1.2.12)
   gives density, width, ranks, speed bin, CL support map, tRCD/tRP/tRAS/tRC/tRFC/tFAW.
   **First step below writes the reader/decoder.** SPD does NOT contain `impedance_ctrl`.
2. **Live trained controller/PHY readback (PRIMARY for `impedance_ctrl` + actual freq)** ⚠ —
   run `al_ddr_cfg_init` (§5) against the running controller, dump MRs (MR0=CL/BL, MR1=ODT/DIC,
   MR2=CWL/RTT_WR, MR5=RTT_PARK, MR6=VREFDQ) and PHY impedance regs. This recovers the exact
   ODT/DIC/VREF/ROUT the stock preboot programmed — the numbers SPD can't give. Do this from a
   chainloaded U-Boot before attempting SPL.
3. **Stock preboot al_boot** — DEAD END for a param table ✅: `preboot-decompile.md` confirms
   DDR training is delegated to the **CVOS agent** (`agent_wakeup v2.10`, mailbox 0xf0070000/
   0xf0090000, poll `0xfbff4150==0x31415926`); al_boot only pokes mailboxes. No timings/cfg in
   the payload. The agent binary (separate) could hold a cfg but is not needed given SPD+readback.
4. **GPL U-Boot `alpine_ubnt/board_cfg.h`** — no DDR params (PLL only) ✅ verified. `cmd_ddr.c`
   uses `al_ddr_cfg_init` (live readback), not `al_ddr_init`. HAL header absent from GPL U-Boot.

## 4. Register bases (from `alpine_v2/include/al_hal_iomap.h`) ✅

`AL_NB_BASE = 0xf0000000`. `al_ddr_cfg_init(nb, ctrl, phy, cfg)` /
`al_ddr_init` use:

| arg | macro | address | hardware.md xref |
|---|---|---|---|
| `nb_regs_base` | `AL_NB_SERVICE_BASE` (`+0x70000`) | **0xf0070000** | nb-service (= preboot agent mailbox) |
| `ddr_ctrl_regs_base` | `AL_NB_DDR_CTL_BASE` (`+0x80000`) | **0xf0080000** | memctl (uMCTL2) ✅ |
| `ddr_phy_regs_base` | `AL_NB_DDR_PHY_BASE` (`+0x88000`) | **0xf0088000** | (PUB PHY, inside memctl 64K window) |
| `ddrc_regs_base` | — | NULL for V2 (V3+ only) | — |
| CCU (coherency) | — | 0xf0090000 | ccu (io_coherency) |
| DDR-ready poll | — | 0xfbff4150 | preboot handshake |

`rev = AL_DDR_REV_ID_ALPINE_V2 (2)`, `ch = 0`. Set `AL_DEV_ID = AL_DEV_ID_ALPINE_V2` at compile.

## 5. BIST / margins / ECC for #29 — works WITHOUT SPL ✅

All against the **already-trained live controller** — safe from a chainloaded U-Boot, no
retrain. Init handle first: `al_ddr_cfg_init(0xf0070000, 0xf0080000, 0xf0088000, &ddr_cfg)`
(`al_hal_ddr.c:662`).

- **Data-eye shmoo / margins (the #29 core):** PHY DATX BIST family in `al_hal_ddr.h:1351`+ —
  `al_ddr_phy_datx_bist_pre[_adv]` (disable VT calc), `al_ddr_phy_datx_bist(cfg, params,
  err_status)`, `al_ddr_phy_datx_bist_post[_adv]`. Params `struct al_ddr_bist_params`
  (`:813`: mode LOOPBACK/DRAM, pattern WALK0/WALK1/LFSR/USER, word count). Sweeping RDQS/WDQS
  delay while running BIST = the shmoo the Annapurna `dram_margins` produces.
  - NOTE ✅: Annapurna `dram_margins` runs a **prebuilt SRAM agent blob** (`cmd_dram_margins.c`
    memcpy's `agent_ddr_margins_arr` to SRAM), NOT HAL calls. Our port uses the HAL BIST
    directly — cleaner, no blob.
  - ⚠ RUNTIME: Annapurna `dram_margins` **crashed the live U-Boot with a Synchronous Abort**
    (read-only capture, [uboot-2015.07-hal-capture.md](uboot-2015.07-hal-capture.md)) —
    the blob is fragile; treat as read-with-care. Extra reason to use the HAL BIST path.
- **A/C BIST:** `al_ddr_phy_ac_bist(cfg, err_status, pat)` (`:1362`).
- **ECC status/inject (needs ECC on — likely OFF on this board, see §3):** `al_ddr_ecc_status_get`,
  `al_ddr_ecc_cfg_get`, `al_ddr_ecc_data_poison_enable/disable`, `al_ddr_ecc_corr/uncorr_*_clear`
  (`al_hal_ddr.h:1381`+; Annapurna U-Boot wrappers `cmd_ddr.c:86/145`).
- **Training results:** `al_ddr_phy_training_results_get/print` (`:1439`) — per-octet WL/DQS-gate/
  read/write-eye deltas; `al_ddr_phy_training_results` struct `:1290`.
- **Address translate (for targeted poison/BIST):** `al_ddr_address_translate_sys2dram`
  (Annapurna `cmd_ddr.c:175`).
- **PMU (bandwidth counters, not margins):** `al_hal_ddr_pmu.h` — `al_ddr_pmu_*` on
  `AL_NB_SERVICE_BASE`. Useful for perf, separate from shmoo.

**#29 quick win = port these as U-Boot commands on the delroth/kernel HAL, run from the
chainloaded U-Boot (Stage-1 already builds).** No SPL, no DDR retrain. Only *changing DDR
frequency* needs the SPL retrain path (§6).

## 6. SPL integration plan (staged)

Prereq: Stage-1 chainload U-Boot builds ✅ (`uboot-port-plan.md` §9). DDR work layers on
`uboot-port/` + `scripts/uboot-build.py`.

- **S0 (now, no SPL):** add `mach-alpine` DDR HAL sources (kernel-tree copy) + a `ddr` command
  group backed by `al_ddr_cfg_init` → BIST/margins/ECC/training-dump (§5). Runs in chainloaded
  U-Boot-proper. Delivers #29 tooling + recovers `impedance_ctrl`/actual-freq params (§3 src 2).
- **S1 params:** freeze `al_ddr_init_cfg` for our board from SPD (§Params src 1) + live readback
  (src 2). Store as `board/annapurna/alpine/alpine_ddr_cfg.c`.
- **S2 SPL skeleton:** `CONFIG_SPL` running from SoC SRAM (`AL_LL_SRAM_BASE 0xf2000000`, S2 link
  base 0xf2200000; §6b). SPL does: minimal clock/PLL (Annapurna `pll_init.c` + `al_pll_init`), then
  `al_ddr_init(&cfg)`, then load U-Boot-proper to 0x1100000.
- **S3 wire HAL into SPL:** compile `al_hal_ddr_init_alpine_v2.c` + `al_hal_ddr_alpine_v2.c` +
  `al_hal_ddr.c` + reg headers with `AL_DEV_ID=AL_DEV_ID_ALPINE_V2`. Shim `al_hal_reg_utils`/
  `al_hal_plat_services` (readl/writel, udelay, printf) to U-Boot equivalents (§7).
- **S4 boot-ROM handshake ⚠:** to boot from reset without Annapurna S2, the mask ROM must accept
  our SPL in the **S2 SPI-loader format** (`"S2"` header, SPI off 0, link 0xf2200000 —
  `nor-boot-chain.md` §1, `preboot-decompile.md`). Contract NOT yet fully reversed (S2 jumptable
  @0xf22000fc unrecovered). Fallback: keep Annapurna S2, replace only al_boot's DDR-agent step.
- **S5 remap:** program DRAM remap for the 3–4 GiB PCIe hole (`al_addr_map_dram_remap_set`) to
  reproduce the two-bank layout.

### What compiles as-is vs needs shims
- **As-is:** `al_hal_ddr_init_alpine_v2.c`, `al_hal_ddr_alpine_v2.c`, `al_hal_ddr.c`, all
  `*_alpine_v2.h` / `al_hal_ddr_jedec_ddr4.h` / `al_hal_ddr_cfg.h` — pure register logic.
- **Shims needed:** `al_hal_plat_services.h` (al_reg_read32/write32 → U-Boot readl/writel;
  al_udelay; al_dbg/al_err printf), `al_hal_types.h` (al_bool/al_phys_addr_t), `al_hal_common.h`.
  Kernel tree has Linux-flavoured versions to adapt: `.../HAL/include/`. Small, mechanical.
- **`AL_DEV_ID` gating:** the source is multi-SoC via `#if AL_DEV_ID`. Fix to
  `AL_DEV_ID_ALPINE_V2` so the V2 struct layout / ZQ-segment counts (2) / MR set compile.

## 6a. Overclock recoverability — test in RAM, commit to NOR last

Same rule as the MTD/NAND work: do whatever we like, because every test is non-persistent
and the persistent thing is backed up. Layered, weakest failure to worst:

1. **Test in RAM/SRAM, never NOR.** The overclock SPL is loaded + run via the *existing*
   stock boot chain (reboot → stock U-Boot → load SPL to SRAM → jump). NOR's S2 blob is
   untouched → a hang/failed-train recovers by **power cycle** (boots normally).
2. **DDR config is volatile.** PLL + controller/PHY are registers; a power-cycle/SoC reset
   wipes them to defaults. No "stuck overclocked" state exists.
3. **Watchdog catches a training hang.** Arm SP805 (`0xfd88c000`) before `al_ddr_init`; a
   deadlock at an unstable freq → watchdog reset → BootROM → stock boot chain.
4. **Validation gate — never trust un-validated DRAM.** Run memtest + HAL BIST (§5) at the
   new freq BEFORE handing DRAM to anything. Instability = detectable BIST/memtest failure,
   not silent corruption. Fail → fall back to known-good, don't proceed.
5. **NOR touched LAST, reversibly.** Only flash SPL→NOR after many stable RAM-loaded boots.
   Fallbacks: full NOR image + S2 blob dumped (reflash); AL-324 BootROM UART/USB recovery;
   external SPI programmer on the MX25U25635F.

Staged progression, each step BIST-gated: **1866 (SPD-validated) → 2133 → 2400** (reclaim the
K4A8G165WB-BCRC die's marked bin the SPD capped) → push until BIST fails, record the margin.

## 6b. SRAM-stage retrain — facts for the first build (#393)

PLL values, `tmg` per rate and the CNTFRQ coupling: [ddr-eeprom-0x57.md](ddr-eeprom-0x57.md) §11.
HAL paths below are under `tmp/refs/delroth-alpine_hal/`.

### SRAM on AL-324

| region | base | size | source | status |
|---|---|---|---|---|
| LL SRAM | `0xf2000000` | 256 KiB | `platform/alpine_v2/include/al_hal_iomap.h:74-75` | no user in stock or our code; never read on this box |
| "ADV_ETH" SRAM | `0xf2200000` | 1 MiB | `al_hal_iomap.h:76-77` | **stock S2 executes here** (link base, [nor-boot-chain.md](nor-boot-chain.md)) |
| PBS int-mem SRAM | `0xfbff4000` | small | `al_hal_iomap.h:344,353-363` | DEV_INFO / shared_params / EL3 agent; not for code |

- `0xf2200000` is the proven choice. The S2 runs from it *across an NB PLL relock*: it calls
  `al_pll_freq_set` + `al_pll_channel_div_set` on `0xfd860c00` from there
  (`docs/nor-reference/preboot-s2-decompiled.c:677-681`).
- The HAL calls it eth SRAM: unit 0 at `0xf2200000`, unit 2 at `0xf2280000`, 416 KiB each
  (`al_hal_iomap.h:80-85`).
  - Nothing in our tree or the HAL `.c` files references `AL_ETH_SRAM_*`.
  - Whether the full 1 MiB is contiguous RAM (the gaps `0x68000-0x7ffff`, `0xe8000-0xfffff`) is not known.
- Size budget: the whole stock S2 (`al_ddr_init` + SPD + PLL + UART) is 25,044 B of Thumb-2.
  AArch64 output will be larger; measure on first build.
- **First check, from awto-uboot** (a fault there aborts U-Boot, not Linux): `md`/`mw` on
  `0xf2000000` and over `0xf2200000-0xf22fffff`.
- U-Boot maps all of `0xf00a0000-0xffffffff` as Device + PXN/UXN
  (`uboot-port/board/annapurna/alpine/alpine.c:78-83`). To jump into SRAM: add a Normal,
  executable region for it, or turn the MMU and caches off first.

### DRAM during `al_ddr_init` — contents do not survive

- `al_ddr_reset` holds the DDRC, PUB and PHY in reset for 100 µs (`ddr/src/al_hal_ddr_init_alpine_v2.c:4002-4021`).
- Controller init re-runs DRAM `RESET_n` (`INIT1.dram_rstn_x1024`, `:2083`) and the PUB `PIR` init (`:3975`).
- Training (`al_ddr_phy_training`, `:4656`) writes PHY data-training patterns to DRAM.
  - The HAL never programs `DTAR0-2` (no writes to `dtar[]`), so the target is the PUB reset
    default. That default is not in any source we hold.
- Refresh stops for the whole sequence. #244 showed a refresh stall alone hangs the box.
- **Treat all DRAM as lost.** awto-uboot cannot retrain in place: its code, stack, heap and
  the console buffer are in DRAM.
- What stays outside DRAM:
  - The DRAM remap and NB config live in NB `global` registers, not in `ddrc_hold_reset`.
    Expected to survive; verify by readback.
  - The UART is on the SB (`sb_clk` 500 MHz), so the console survives the NB relock.

### Minimal call sequence

Mirrors S2 `ddr_bringup_orchestrator` ([ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md)),
minus SPD parsing: `tmg` comes in pre-computed.

In awto-uboot (DRAM), before the jump:
1. Quiesce every DMA master U-Boot started (al_eth, AHCI, xHCI/USB, PCIe). Secondary CPUs are
   already parked in the EL3 agent ([boot-select.md](boot-select.md)).
2. Arm the SP805 watchdog (`0xfd88c000`, §6a item 3). It is on the SB, so it survives the relock.
3. Copy the stage image + `al_ddr_init_cfg` to SRAM, flush the D-cache, disable MMU/caches
   (or map SRAM executable), then branch.

In the SRAM stage (stack in SRAM, no DRAM access):
1. Program the NB PLL: the REV1 `al_pll_freq_set_v1` order, then `al_pll_channel_div_set(ch0, div, reset=0, apply=1)`.
   Poll `status_7` PLL_LOCK, then DIV state 6/7. Values in ddr-eeprom-0x57.md §11.
2. `al_ddr_init(&cfg)` with the rate's `tmg` (`:5552`). Returns <0 on a training failure:
   print it, then fall to the watchdog.
3. Gate the result:
   - `al_ddr_cfg_init`, then `al_ddr_phy_datx_bist` in DRAM mode (§5).
   - `al_ddr_phy_training_results_print`.
   - An SRAM-resident walking/LFSR memtest over a few MiB.
4. Report on the UART. Then either:
   - first milestone: watchdog reset (nothing persistent touched); or
   - next: copy a u-boot.bin stashed in SRAM back to `0x1100000` and jump. This needs the 1 MiB
     region to be contiguous, and a DT timer `clock-frequency` fixup (CNTFRQ is stale, §11).
- Timing inside the stage: HAL `al_udelay` through the shim uses the arch counter. That counter
  runs 14 % / 29 % fast at 2133 / 2400 against the stale CNTFRQ. Scale by the new NB/16 or use an SB timer.

### Reuse from `uboot-port/board/annapurna/alpine/` (#65, #80)

| have | file | role in the stage |
|---|---|---|
| ✅ | `al_ddr/al_hal_ddr.c`, `al_ddr/al_hal_ddr_alpine_v2.c` | `al_ddr_cfg_init`, BIST, training-results print |
| ✅ | `al_ddr/al_hal_ddr*.h`, `al_hal_ddr_phy_regs_alpine_v2.h`, `al_hal_ddr_ctrl_regs_*.h`, `al_hal_nb_regs_v1_v2.h`, `al_hal_ddr_jedec_ddr4.h` | register maps |
| ✅ | `drivers/net/al_hal_shim/` | plat shim; needs a no-printf/SRAM build of `al_udelay` / `al_dbg` |
| ✅ | `al_cpupll.c` `pll_program()` | the same REV1 sequence for the CPU PLL; generalise the base, add the ch0 divider write |
| ✅ | `al_ddr/Makefile` `AL_DEV_ID` pin | reuse as-is |
| ✅ | `al_hal_ddr_init_alpine_v2.c` (178 KB src), `al_hal_ddr_init.h`, `al_hal_ddr_common.h`, `al_hal_ddr_jedec_ddr3.h` | copied verbatim into `al_ddr/` (§6c) |
| ✅ | SRAM-linked stage binary + entry stub | `al_ddr/ddrtrain/` (§6c) |
| ✅ | `al_ddr_init_cfg` for ea16 | `al_ddr/ddrtrain/stage.c` from §8 + §11 |

- `ddr bist` from the prompt stays refused (#244). The stage is the only place BIST runs in DRAM mode.

## 6c. `ddrtrain` — milestone 1 build (#393)

Code: `uboot-port/board/annapurna/alpine/al_ddr/ddrtrain_cmd.c` (command), `al_ddr/ddrtrain/` (stage), `scripts/ddrtrain_stage.py` (stage build, run by `build-uboot`).

### Use (at `awto-nas#`)
```
ddrtrain regs                     # gate regs only: eth0 adapter, BIG_SRAM_EN, PBS LL PASW, NB PLL, CNTFRQ
ddrtrain probe eth|ll             # open the SRAM, write/read one word per 4 KiB (hang = SRAM not usable)
ddrtrain 1866|2133|2400 [eth|ll] [hold] [mib N]
```
- Run order: `regs` → `probe eth` → `1866` (replay proves the path) → `2133` → `2400`.
- Default location `eth` (`0xf2200000`). `ll` refuses while the PBS LL PASW `WIN_SIZE` is 0.
- `mib N`: LFSR memtest size at `0x01000000`, default 4, max 256.
- `hold`: stop the SP805 at the end and spin. Recovery is `./dev.py power-cycle`.
- Without `hold`, the run ends in an SP805 reset, which boots the stock chain at the 1866 strap/EEPROM rate.

### Sequence
- U-Boot side:
  1. `eth_halt`, `usb_stop`, `dm_remove_devices_active`, `al_eth_flr_all`.
  2. Open the SRAM. For eth, use the vendor `al_dram_margins_agent_init` order: eth0 adapter power-up if `ADAPTER_DIS`, then `BIG_SRAM_EN=3`.
  3. Copy with 64-bit stores, then verify by readback. Write params at `+0x40`.
  4. Measure the SP805 clock against the arch timer over 1 ms, then arm it.
  5. `dcache_disable`, `icache_disable`, then branch.
- Stage side (MMU off, I-cache on):
  1. `al_ddr_cfg_init`, then hold the DDRC/PUB/PHY in reset.
  2. NB PLL REV1 relock + ch0 divider (§11 values).
  3. Set the counter tick to `ch0 / (1 + cnt_control.SCALE)`.
  4. `al_ddr_init`, then the training results, MR0-6, DATX BIST (DRAM mode, LFSR) and the 2-pass LFSR memtest.
  5. Print `ddrtrain: RESULT PASS|FAIL`, then reset (or hold).
- Any exception prints ESR/ELR/FAR from the stage's own vectors, then resets.

### Watchdog = stall timer
- The stage pets the SP805 on every UART char and every 256 KiB of memtest. A reset fires 375 ms after the last pet.
  - SP805 behaviour: it resets on the 2nd expiry, so LOAD = stall / 2.
- The longest silent phase is `al_ddr_init`. Its bound:
  - Stock S2 `SPD I2C Address: 57` → `Executing next!` = 297 ms on 5 boots (`tmp/logs/unvr-console.log.1`, 2026-12).
  - That span covers `al_ddr_init` plus the SPI load of stage 3, so it is an upper bound.
  - × 1.25 = 371 → **375 ms**.
- The stage prints `al_ddr_init` time and the PLL/divider lock times. Tighten from those.

### Build facts (2026-12-02 build)
- Stage: 38,296 B image; 71,088 B footprint including a 32 KiB stack. Same for both link addresses. Fits LL (256 KiB) and eth unit 0 (416 KiB).
- `al_ddr_init` alone is 13.6 KB (inlined).
- u-boot.bin: 930,472 B. The NAND partition is 1 MiB (`flash-uboot-linux.py` `PART_SIZE`).

### Open
- The SRAM is unusable from Linux: both regions hung woomera on one `/dev/mem` access. What gates them: #393 comments.
  `probe` is the first test.
- Secondaries are parked in the EL3 agent, which lives in DRAM (`0x1000`). DRAM is destroyed under them.
  - A wake-up (SEV, IRQ) runs garbage.
  - Nothing in the stage sends SEV or unmasks IRQs.
- Whether NB `global` (remap, `cnt_control`) survives the DDRC reset: the stage reads `SCALE` after the relock. Remap is not checked.
- §8's `addrmap` / `impedance` are EEPROM-derived and not read back from the live controller (§9).

## 7. Dependencies to port alongside DDR
- **PLL/clock** before DDR: Annapurna `board/annapurna-labs/common/pll_init.c` + `al_pll_init`
  (`preboot FUN_01023ed4`). Sets DDR ref clock → `tmg.ref_clk_freq_mhz` / `ddr_freq`.
- **SerDes:** NOT needed for DDR (only PCIe/SATA PHY). Skip for SPL DDR.
- **HAL plat shim** (§6). No serdes/PCIe pulled in by the DDR files (checked — DDR src includes
  only ddr + reg-util + plat-services).

## License note
- DDR HAL is **tri-licensed**: Annapurna Commercial **OR GPLv2 OR BSD-3-Clause** (header,
  `al_hal_ddr_init.h:1-34`). Same header on the kernel-tree copy.
- U-Boot is **GPLv2**. Using the HAL under its **GPLv2** option is compatible ✅.
- Prefer the **kernel-tree copy** (`urnvr-kernel-4.19.152/.../HAL/ddr/`) as origin: it ships in
  the stock published GPL source, so provenance is a clean GPLv2 distribution (not an RE of a
  binary). It is byte-identical to delroth's (`diff -q` = IDENTICAL ✅).
- Keep the tri-license header intact on every ported file; record derivation in
  `docs/issues/36-licence-derivation-ledger.md`.

## Concrete status + next
- **DONE — DDR cfg (#67):** live `0x57` dumped (`scripts/read-ddr-spd.py`, 16-bit path) +
  decoded through the Annapurna S2 algorithm ([ddr-s2-parser-analysis.md](ddr-s2-parser-analysis.md))
  → full ea16 `al_ddr_init_cfg`. The §3 "what" is resolved.
- **DONE — chainload U-Boot:** builds (`scripts/uboot-build.py`); `CMD_MEMTEST` widened +
  `CMD_MEMORY` (md/mw) added for live DDR-register inspection.
- **NEXT (S0):** test the chainload U-Boot on woomera (reboot → stock U-Boot → load
  `u-boot.bin` @0x1100000 → `go` → `mtest` on live DRAM). Port the HAL + a `ddr` command
  backed by `al_ddr_cfg_init` for BIST/margins on the running controller (§5). No SPL yet.
- **NEXT (S2/S3 — overclock):** SPL from SRAM (§6) using the decoded cfg → `al_ddr_init` at a
  parametrised freq → memtest/BIST gate (§6a). 1866 known-good first, then step up.
