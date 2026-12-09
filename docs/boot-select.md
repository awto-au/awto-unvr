# Boot selection without a console (#338)

awto-uboot picks a **boot profile** from its saved env; Linux sets it over SSH. No serial console needed.

## Use

```
./dev.py boot-next status                 # bootonce / bootdefault, running profile, bootcmd in sync?
./dev.py boot-next truenas --reboot       # one boot of TrueNAS, then back to the default
./dev.py boot-next truenas --default      # TrueNAS every boot
./dev.py boot-next fedora [--default]     # clear bootonce (or bootdefault)
```

- Works from Fedora and TrueNAS: `scripts/uboot_env.py` is piped to the box's `python3` (no `fw_setenv` needed).
- Hung profile -> `./dev.py power-cycle`: `bootonce` was cleared before that boot, so the next one is the default.
- Running profile: `awto.profile=<name>` on `/proc/cmdline` (absent = Fedora's `/boot/uImage`).

## How

- `bootcmd` (= defconfig `CONFIG_BOOTCOMMAND`):
  - `bootsel = bootonce` if set (then `setenv bootonce; saveenv` **before** booting), else `bootdefault`.
  - `bootsel` set and not `fedora` -> from p2 `/boot/awto/<bootsel>/`: `uEnv.txt` (imports only `bootargs_alt`), `uImage`, `unvr.dtb`, `initrd` (raw); `bootm` with `bootargs_alt`.
  - Any load or `bootm` failure -> bootargs restored -> the unchanged Fedora path (`/boot/uImage`, `/boot/unvr.dtb`).
- Profile `usb` (#360): `usb start`, then the same four files from `usb <d>:2` `/boot/awto/usb/` (p2 of the USB device). No USB device / load failure -> Fedora path. `boot-next usb` skips the on-box presence check.
  - Stick (SanDisk Cruzer Switch, serial in `lsblk -o SERIAL`): MBR, p1 200 MiB FAT32 `USBBOOT-ESP` (reserved), p2 ext4 `awto-usb` made with `-b 4096 -O ^metadata_csum,^64bit,^metadata_csum_seed,^orphan_file` (U-Boot reads only).
  - Stage: mount p2 on the box (`mount /dev/disk/by-id/usb-*-part2 /run/usbp2; mkdir -p /run/usbp2/boot/awto`), then `./dev.py boot-next stage usb --uimage F --dtb F --initrd F --bootargs '<Fedora cmdline>' --base /run/usbp2/boot/awto`; umount. Kernel/dtb = SSD `/boot/uImage` + `/boot/unvr.dtb`; initrd = the 512 B empty cpio of `fedora-alt` (loader requires one; root stays on the SATA SSD by PARTUUID).
  - Result 2026-11-17: `boot-next usb --reboot` -> `awto.profile=usb`, ssh back in 44 s (default Fedora path 44 s). Profile with initrd removed -> `profile=fedora` in 52 s, `bootonce` cleared. Console log not captured (no tio running).
- Load map: uImage `0x02000000`, uEnv/dtb `0x0f000000`, initrd `0x20000000`. Limits enforced by `scripts/_bootsel.py` at stage time.
- U-Boot only **reads** filesystems (#347). Its only write is `saveenv` to NOR.
- Profiles live on p2 (ext4), not the ESP: ESP has ~120 MiB free and holds UEFI experiments; U-Boot's ext4 read of p2 is the proven #216 path.
- Env: NOR mtd "Factory" (`0x1e0000`, 64 KiB, not redundant). Linux DT no longer marks it `read-only`.
  - Every write: CRC check of the old env, raw backup to `tmp/bootsel/env-<stamp>.bin`, erase, write, read-back compare.
  - A torn write = bad CRC = U-Boot's compiled defaults = Fedora.

## UniFi stick: what decides "stick in => unifi" (#383)

- Nothing in U-Boot looks at the stick for profile `unifi`. Until 2026-12-09 `bootcmd` ran `usb start` only when `bootsel = usb`; `unifi` loaded from `scsi` (the SATA SSD, `/boot/awto/unifi/`).
- Hazard since the SATA SSD was wiped (2026-12-02): any non-`usb` profile (`unifi`, `rc5`, ...) looks on `scsi`, finds nothing, then `/boot/uImage` on scsi also fails -> parked at `awto-nas#`, no console. Fixed for `unifi` only: bootcmd now also does `usb start` + `usb <d>:2` for `bootsel = unifi` (sandbox case `bootonce-unifi-usb`). The profile must be staged on the USB SSD p2 (`boot-next stage unifi` from the running USB-SSD Fedora does that).
- Not applied to the box until `./dev.py boot-next sync-bootcmd` (saved env overrides the compiled one, #229).
- Cause of every unifi boot: `boot-next ... unifi` set `bootonce=unifi` (`tmp/logs/boot-next.log`: 2026-11-24T11:25:47 and 2026-11-27T12:51:46, each followed by "reboot issued").
- The stick only supplies the root: `uEnv.txt` has `root=PARTUUID=<stick p2> rootwait`. Stick out + unifi profile = kernel waits for the root forever (looks dead, no fallback in U-Boot).
- Consumed once: `bootonce` is cleared + `saveenv`'d before `bootm`. The next power-cycle boots `bootdefault` (Fedora), stick in or out. So "stick out = Fedora" was the power-cycle, not the stick.
- The 2026-11-27 ~12:35 power-cycle with the stick in booted Fedora because `bootonce` had been consumed on 11-24; 12:52 unifi = the 12:51 `bootonce=unifi`.
- Not reproduced: the "again after the power cycle" unifi boot. Log shows the 2026-11-28T13:27 boot as `profile=fedora, bootonce=-`. If it recurs: `./dev.py boot-next status` before the power-cycle and console-peek the `== boot profile` line.
- Side effect: `saveenv` in the `bootonce` branch also stores `bootsel` (env backup 2026-11-27 has `bootsel=unifi`). Harmless: the first statement of `bootcmd` recomputes it from `bootdefault` every boot (a Fedora boot with `bootsel=unifi` saved was observed on 11-27 ~12:35).
- Design note (not changed): with `bootdefault=usb`, the loop `for d in 0 1 2 3` takes the first USB device whose p2 has `/boot/awto/usb/` (all 4 files). A stick carrying that directory would silently win over the USB SSD. The UniFi stick must not have `/boot/awto/usb`.

## Changing bootcmd

- Edit `CONFIG_BOOTCOMMAND` in `uboot-port/configs/alpine_v2_unvr_defconfig`.
- `./dev.py uboot-sandbox` - runs the exact string in U-Boot sandbox (old hush): bootonce/bootdefault/fedora/missing profile/canary. A bootcmd that fails on the box parks it at `awto-nas#` with no console.
- `./dev.py boot-next sync-bootcmd` - the saved env overrides the compiled one (#229); this writes the defconfig string.
- U-Boot binary not reflashed for this: reflashing needs the serial console (tftp via stock), and the saved env wins anyway.

## Stage a profile

```
./dev.py boot-next stage NAME --uimage F --dtb F --initrd F --bootargs '...'
```

- Copies into `/boot/awto/NAME.new`, sha256-verifies, swaps in. `awto.profile=NAME` appended to bootargs.
- TrueNAS profiles are staged by `./dev.py truenas-install` (docs/truenas.md).

## CPU clock + L2 RAM latency (#29)

```
./dev.py boot-next cpu 2100 --l2 4,4 --reboot   # ONE boot: L2 data/tag 4 cycles, then 2100 MHz
./dev.py boot-next cpu 2000 --default           # every boot (cpu_mhz)
./dev.py boot-next cpu stock --l2 stock --default   # clear the persistent values
```

- Env (awto-uboot `board_late_init`, before PCI enumeration; code `uboot-port/board/annapurna/alpine/al_cpupll.c`):
  - `cpu_mhz` / `cpu_mhz_once`: vendor `al_pll_freq_map_v1_100` rate, 1600-2700 step 100. Anything else is refused and printed.
  - `l2_lat` / `l2_lat_once`: `D,T[,S]` = L2 data RAM latency 2-8 cycles, tag RAM latency 2-5 cycles, `S=1` adds the 1-cycle data + tag setup. Stock (al_boot) = `3,3`.
  - `_once` wins over the persistent key of the same pair. If any `_once` is set, both are deleted and `saveenv`'d **before** anything is applied; saveenv failure -> nothing applied.
  - Unset = no change: strap 1700 MHz, al_boot's L2CTLR.
- Order: L2 latency first (slower L2 is safe at any clock), then PLL relock (vendor `al_pll_freq_set_v1`, no bypass). Lock poll 120 us; no lock -> previous setup restored and relocked.
- Console: one `cpupll:` line with EL, ACTLR_EL2, PLL regs/MHz and decoded L2CTLR every boot; then what was applied and the lock time in us.
- Interactive: `cpupll status | set MHZ | l2 D,T[,S]`.
- `boot-next status` prints the four keys.

### Where L2CTLR is set, and why U-Boot may change it

- al_boot's AArch64 EL3 agent (copied to phys `0x1000`; `docs/nor-reference/preboot-alboot-a64agent-*`):
  - `FUN_0102d810` = vendor `al_l2cache_init(1)`: RMN 2096 DFX poll, L2ACTLR, L2CTLR data/tag latency `0b010` (3 cycles) + ECC (bit 21). Runs at EL3, once per cluster, caches off.
  - `FUN_0102a0e4`: `SCR_EL3 = 0x535`, `ACTLR_EL3 = ACTLR_EL2 = 0x73` (literal at agent offset `0x1030`, `tmp/aarch64-agent.bin`), CPUECTLR.SMPEN; `FUN_0102a12c` erets to EL2h (`SPSR_EL3 = 0x3c9`).
- Stock U-Boot, awto-uboot and Linux all run at EL2 (PSCI `smc` from awto-uboot reaches a separate EL3 monitor; Linux "started at EL2").
- AL-324 = one cluster of 4 (MPIDR 0-3) -> one L2CTLR, written by CPU0.
- Cortex-A57 TRM r1p3 (DDI0488H, "L2 Control Register, EL1"): EL2 write needs `ACTLR_EL3.L2CTLR` (bit 4) - `0x73` has it. `ACTLR_EL3` is unreadable at EL2; U-Boot gates the write on `ACTLR_EL2` bit 4 (same value written by al_boot).
- TRM: write only with the L2 idle. U-Boot follows the TRM sequence: `dcache_disable()` (flush, MMU + D off), I-cache off, `isb; dsb sy; msr L2CTLR; isb`, caches back on. Secondaries are parked in the EL3 agent (MMU off); no DMA is running at `board_late_init`.
- The agent's L2 init is guarded by a per-cluster done flag, so PSCI CPU_ON in Linux should not rewrite it. Check from Linux after the first `l2_lat` boot.

## DDR rate (#393)

- Env (awto-uboot, first thing in `board_late_init`; code `al_ddr/ddrtrain_cmd.c` `al_ddrtrain_boot_apply`):
  - `ddr_mhz` / `ddr_mhz_once`: 2133 or 2400. 1866 / unset = nothing (stock S2 trains 1866; EEPROM and stock U-Boot untouched).
  - `_once` wins and is cleared + saved before the jump.
  - `ddr_attempt` (set by U-Boot, never by hand): retrain in flight. Seen at boot with the rate not reached = it failed (watchdog reset back to stock): skipped once, cleared. Rate reached = cleared.
- Chain: stock S2 trains 1866 -> stock U-Boot -> awto-uboot (pass 1) -> SRAM stage retrains -> stage restores the EL3 agent, unpacks pass 2 to `0x01100000`, enters it.
  - SRAM (eth unit 0, 416 KiB): stage | LZMA copy of the payload-less U-Boot | snapshot of DRAM `0..0x7000` (EL3 agent at `0x1000`, secondaries parked in it).
  - Pass 2 is the same U-Boot without the packed copy, so it cannot retrain again. `scripts/uboot-build.py` builds twice (A, then B = A packed inside).
  - Failure (training, BIST, memtest, exception, 375 ms stall) = SP805 reset = box returns at 1866.
- Timers after a retrain: CNTFRQ stays at the strap value (EL2 cannot write it).
  - U-Boot: `CONFIG_ARMV8_CNTFRQ_BROKEN`, `gd->arch.timer_rate_hz` from the NB PLL (`al_nb_timer_hz`).
  - Linux: `ft_board_setup` sets `clock-frequency` on the `arm,armv8-timer` node when the rate differs.
- Manual: `ddrtrain 2133 resume` at `awto-nas#`.
