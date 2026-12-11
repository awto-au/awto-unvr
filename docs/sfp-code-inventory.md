# SFP / SerDes code inventory (awto-unvr)

Input to #382 (who owns shared SFP code) and #395 (sync to awto-sfp-core 48f141f). Inventory only; no code moved.

- Fitted: FS SFP-10GSR-85 (10GBASE-SR optic) on the 10G port (eth2, SerDes group D lane 0). 1G port (eth1) is RGMII to an on-board AR8033 (MDIO addr 4), no SFP.
- Bug 1 = copper 88E1111 module PHY reverting to power-on config; phylib `read_status` returning -EIO/0xffff halts the PHY.
- Bug 2 = odd lane writes through its even partner whose ops/state was never initialised (st1008f 0449e61).
- Overlap column = overlap with awto-sfp-core (`sfp_phy`, EEPROM parse, media decode).

## Linux (modules/al_eth, DTS)

| File | What it does | Overlap | Bug 1 | Bug 2 |
|---|---|---|---|---|
| `modules/al_eth/al_eth_phylink.c` | 10G port link mgmt: phylink + mainline `sfp.c`; PCS ops bring up SerDes, read PCS/MAC link. Only 10GBASE-R advertised; 1G/copper modules rejected by phylink | None in code: EEPROM parse, media select and DDM are mainline `sfp.c`. Same job as awto-sfp-core's EEPROM/media decode | N/A: no module-PHY code here; sfp.c would need an `sfp_add_phy` copper path and 10GBASE-R-only advertising rejects SGMII/1000BASE-X modules | N/A: no partner lane, see below |
| `modules/al_eth/al_eth_main.c` (`al_eth_phy_init`, ~L2700) | 1G RGMII: `phy_connect()` to the AR8033 at MDIO addr 4 via phylib `at803x`, `al_eth_adjust_link` | None | N/A for copper SFP: not an SFP. Generic phylib risk (read error halting PHY) is the at803x driver's, not this code's; not observed, not evidenced | N/A |
| `modules/al_eth/al_eth_main.c` (`al_eth_serdes_init`, `al_eth_serdes_mode_set`, `serdes_mode_get`) | Per-adapter group resolve: `devm_of_phy_get` + `al_serdes_phy_obj()` (#409), mode (KR/SGMII) per group, speed readback | None | N/A | Checked: group resolved once per adapter, NULL-guarded (`serdes_obj`), lane carried in `adapter->serdes_lane` |
| `modules/al_eth/al_eth_main.c` (`sfp_detection_needed`, `gpio_sfp_present`, L875-1062) | Vendor LM-era media/SFP flags parsed from board params; the phylink path overrides for the SFP+ port (L6267) | Vendor logic, none | N/A | N/A |
| `modules/al_serdes_phy/alpine_serdes.c`/`.h` | Maps DT `al-serdes` base; 4 group objects (A-D), `handle_init` for all 4; per-group mode lock + KR/SGMII set; thermal callback | None | N/A | All 4 groups initialised in `alpine_serdes_grp_objs_init()`. Gap fixed: `group_lock/trylock/unlock` indexed the group array with no bound check (see commit) |
| `modules/al_serdes_phy/al_serdes.c`/`.h` | Dispatch `al_serdes_handle_grp_init(grp)` to HSSP `handle_init` (table of 4, all HSSP); cb setters | None | N/A | `handle_init[grp]` has no bound check; only caller loops 0..3 |
| `modules/al_serdes_phy/al_hal_serdes_hssp.c` + `_interface.h`, `_regs.h`, `_internal_regs.h` | Vendor HSSP SerDes HAL (4 lanes/group, reg page = lane): TX/RX advanced params, TX deemph, rx_equalization, eye diag, rate-change flow. Same file vendored in U-Boot (hal-drift guard) | None (vendor Annapurna HAL; awto-sfp-core has no Alpine SerDes) | N/A | No even/odd partner coupling: every lane accesses only its own page (`reg_page = lane`); all-lane operations loop `AL_SRDS_NUM_LANES`; the vtable (incl. `udelay_cb`/`msleep_cb`) is filled by `handle_init` for the whole group, so an odd lane has the same ops as lane 0. Not-initialised case possible only via out-of-range lane (see audit) |
| `modules/al_eth/al_init_eth_lm.c`/`.h` | Static SerDes TX/RX parameter tables (10G optic, DA) and `al_eth_serdes_static_tx/rx_params_set`, `..._get`; applies to `lm_context->lane` on the group obj | Same job as awto-sfp-core's per-media tuning table only if one exists there; not compared | N/A | Lane taken from board params (validated `<= 3`, `al_eth_boardparams.c:74`); NULL `serdes_obj` / ops guarded |
| `modules/al_eth/al_eth_sysfs.c` (L231-570) | sysfs TX/RX param knobs, range-clamped; skipped when `serdes_obj` NULL (1G) | None | N/A | NULL-guarded |
| `modules/al_eth/al_eth_boardparams.c` | DT -> board params (media type, `serdes-grp`, `serdes-lane`, `sfp_plus_module_exist`, phy-mode); validates lane/grp `<= 3` | None | N/A: media types SGMII/1000BASE-X parsed but the SFP+ port DT is `10gbase-r` | Bounds-checked |
| `dts/alpine-v2-ubnt-unvr-ea16.dts` (eth1, eth2, `sfp0`, `sfp_i2c`, `sfp-thermal`) | eth2: `10gbase-r`, `serdes-grp=<3>`, `serdes-lane=<0>`, `sfp=<&sfp0>`, `managed="in-band-status"`; sfp0 `sff,sfp` on PCA9546 ch1 | Mainline binding | N/A | N/A |

## U-Boot (uboot-port)

| File | What it does | Overlap | Bug 1 | Bug 2 |
|---|---|---|---|---|
| `drivers/net/al_eth/alu_eth_sfp.c`/`.h` | SFP EEPROM read (i2c 0x50 over DT `sfp-i2c-bus`), SFF-8472 media decode (10G SR/LR/LRM/ER, DAC, 1000BASE-X), vendor/part strings, A2h soft TX_DISABLE clear (#345) | **Direct overlap** with awto-sfp-core EEPROM parse + media decode | N/A: decode only, no module-PHY access. The decode returns `ALU_SFP_1000BASE_X` for 1G/copper modules and the 10G port refuses them; there is no `sfp_phy_check()`/SGMII init to call because no SGMII path exists | N/A |
| `drivers/net/al_eth/alu_eth_10g.c` | 10G DM_ETH front end: `sfp_check` (probe + TX enable), `al_serdes_10g_init()`, status | Calls the overlapping decode | N/A: fixed 10GBASE-R, no SGMII bring-up after which `sfp_phy_check()` would run | N/A |
| `drivers/phy/al_serdes/al_serdes_10g.c`/`.h` | Group D lane 0 only: DT reg base, builds a stack `al_serdes_grp_obj` via `handle_init` per call, signal-detect read, applies optic TX/RX EQ, `serdes` cmd, `eth diag` readbacks (`tx_params_get`, `lane_status_get`) | None | N/A | Single lane (group D lane 0) hard-coded; obj built fresh each call. Gap fixed: `lane` argument of the two readbacks was unchecked |
| `drivers/phy/al_serdes/al_hal_serdes_hssp*.{c,h}` | Vendored copy of the HSSP HAL | None | N/A | As Linux copy |
| `drivers/net/al_eth/alu_eth_boardparams.c`, `alu_eth_diag.c` | DT -> board params (`serdes-grp`, `serdes-lane`, default `3 - port`); `eth diag` prints SerDes state | None | N/A | `serdes_lane` unvalidated from DT before reaching HAL (fixed at the HAL boundary) |
| `drivers/net/al_eth/alu_eth_1g.c` | 1G RGMII: phylib `phy_connect` to AR8033, clears BMCR_PDOWN left by Linux, `phy_startup` | None | N/A for copper SFP: on-board RGMII PHY; no HWCFG revert case evidenced | N/A |
| `arch/dts/awto-alpine-v2-unvr-uboot.dts`, `board/annapurna/alpine/alpine.c` | `sfp-i2c-bus` phandle, PCA9546 mux, SerDes initialised by preboot (`group_cfg_eth_kr_mode`) | None | N/A | SerDes group/lane config done by preboot, not here |

## Host tooling

| File | What it does | Overlap |
|---|---|---|
| `scripts/sfp-ddm.py` | SSH read of SFF-8472 A2h DDM block + status byte | EEPROM/DDM decode overlaps awto-sfp-core / `tools/serdes-tune` |
| `tools/serdes-tune/` (Rust: `sff8472.rs`, `sfp.rs`, `serdes.rs`, `sweep.rs`) | SFP+ EEPROM/DDM decode, TX-EQ tap sweep + iperf; host-side | SFF-8472 decode overlaps awto-sfp-core |
| `scripts/serdes-tx-sweep.py` | TX tap sweep + throughput (#121) | None |
| `scripts/find-serdes-params.py` | Find `al_serdes_adv_tx_params` tables in vendor binaries | None |
| `scripts/eth-link-status.py`, `eth-watch.py`, `bench-all.py` | Link/stat readers; no SFP logic | None |

## Findings

- Overlap with awto-sfp-core is limited to SFF-8472 EEPROM parse/media decode: three copies (U-Boot `alu_eth_sfp.c`, `tools/serdes-tune/src/sff8472.rs`, `scripts/sfp-ddm.py`) plus mainline `sfp.c` on Linux. Alpine SerDes code (HSSP HAL, static param tables) has no counterpart in awto-sfp-core.
- Bug 1 (copper SGMII module PHY): no code path. Neither Linux nor U-Boot configures a module PHY: Linux is 10GBASE-R-only phylink + `sfp.c`; U-Boot decodes media only and refuses 1000BASE-X. `sfp_phy_check()` and the 300-53 `read_status` have nothing to attach to until a copper/SGMII SFP path exists. The 1G port is an on-board AR8033 on phylib, not a module PHY.
- Bug 2 (odd lane via even partner): no partner-lane coupling in the Alpine HAL; no RX-calibration glue is invoked in this repo's active path (the vendor `rx_equalization` is in the HAL but not called from Linux or U-Boot glue). Residual risk was unvalidated group/lane indices; see the audit commits.
- "Not applicable" statements above rest on: DT `phy-mode = "10gbase-r"` for eth2, `al_eth_phylink.c` header (only 10GBASE-R advertised), `alu_eth_sfp.c` decode (no PHY access), `alu_eth_1g.c` (on-board AR8033).
