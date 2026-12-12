# boottest

Bare-metal aarch64 payload: raw tests at the chosen CPU clock instead of Linux (#29, #414).
Entry at EL2, link/load/entry `0x02100000`, one image. Output on the DW UART (polled, no init), 115200.

## Build

- `./dev.py boottest-build [--selftest] [--param NAME=VALUE ...]` -> `tmp/boottest/`; log `tmp/logs/build-boottest.log`.
- Counts are build params (`scripts/build-boottest.py` `PARAMS`); known answers are generated per build by running the same `kernels.h` on the host.
- `--selftest`: S1 + S4 kernels cross-built for aarch64, run under `qemu-aarch64-static`, compared with the host answers.
- No `mkimage` on the host: `scripts/build-boottest.py` packs the legacy headers itself.

| file | use |
|------|-----|
| `boottest.bin` | raw; `go 0x02100000` (caches/MMU as U-Boot left them) |
| `boottest-kernel.uimg` | IH_OS_LINUX/KERNEL: `bootm` identical to a kernel boot (MMU + caches off, EL2, x0 = dtb) |
| `boottest-standalone.uimg` | IH_OS_U_BOOT/STANDALONE: `bootm <addr>` (U-Boot state kept, called as `entry(argc, argv)`) |
| `initrd` | 512 B dummy; the profile loader requires one |

## Stages (run order; `S<n> <name> start` is printed before, `S<n> PASS|FAIL` after, each line flushed)

- S0 uart: banner (EL, MIDR, MPIDR, SCTLR_EL2, ACTLR_EL2, CPUECTLR, CNTFRQ, PLL MHz), a 128-char line twice, DLL/DLH divisor, 200 chars timed against CNTVCT (first THR write -> TEMT) vs `500 MHz / (16 div) / bits`; PASS = within 3 %.
- S1 integer: mul/udiv/madd/rev/clz chain; run in the entry state (reduced count if the MMU is off), then again with MMU + caches on.
- S2 memory: 64 MiB at `0x40000000`: walking 1s/0s, address-in-address, xorshift; read back cached, then after `dc civac` of the window.
- S3 cache: cvac / ivac-after-cvac / civac / `dc zva` / `ic ialluis` / tlbi / dsb / isb rounds + re-verify.
- S4 fp/neon: double + float chain (fdiv, fsqrt) and 128-bit vector mul/xor with q-register loads/stores to RAM. Needs `fp.c` (no `-mgeneral-regs-only`).
- S6 smp: PSCI CPU_ON cores 1-3 (`0xC4000003`, mpidr = index); each core runs S1 + S2 (own 16 MiB slice) + S3 concurrently; secondaries report by mailbox only. Core0 prints PSCI return codes.
- S7 idle-wake: per core, x19-x30 + SP + stack canary set, `sevl; wfe; wfe`, all checked after wake. Wake source = generic timer event stream (`CNTHCTL_EL2.EVNTEN`).
  - Variants: A short sleep, B short + 20 us spin before the checks, C ~1 ms sleep, D long + settle, E short with each core `sev`-ing its peers.
- S8 wfi-wake: GICv3 from EL2 (dist `0xf0200000`, redist `0xf0280000` walked by affinity, from `alpine-v2.dtsi`), wake = CNTV PPI 27 (`CNTV_TVAL`/`CNTV_CTL`). Same register/SP/canary checks as S7.
  - Setup per core: `ICC_SRE_EL2`, `GICR_WAKER`, PPI 27 group 1 + enable, `ICC_PMR/IGRPEN0/1`, `HCR_EL2.IMO|FMO`; core0 also `GICD_CTLR |= ARE_NS|G1A|G1`. Each step is printed on core0 before it runs; GIC polls time out at 1 ms.
  - Sleep = arm timer, `dsb`, `wfi` with DAIF.IF masked (`cpu_do_idle` shape). Probe (1 shot, core0) is printed before the all-core runs.
  - Variants: A/B/C/D = short (`S8_SHORT_US`) / short+20 us spin / long (`S8_LONG_US`) / long+spin, IRQ left masked (WFI wake only). E-H = same with the IRQ unmasked right after the check: taken in `irq_handler` (disables CNTV, ICC ack/EOI, counts `irq_count`), then re-checked.
  - Prints per variant: mismatches per core, IRQs taken per core, count of non-27 INTIDs. E-H FAIL if core0 took none.
  - Hang after `S8 probe` = WFI not woken by the PPI (no fallback waker; watchdog resets). Last `S8 gic core0:` line names the stuck step.
- Soak: `--param SOAK_REPEAT=N` repeats S1, S2, S4, S6, S7, S8 N-1 more times (after the normal run, before S5); `SOAK pass i/N` is printed. Scale `S8_ITERS_*`, `S7_ITERS_*` for time per pass.
- S5 EL1+MMU (last: one-way): own 4 KiB-page identity tables (WB inner-shareable, device attrs `0xf0000000+`), `HCR_EL2.RW`, `SCTLR_EL1`, `eret`, then S2 + S3 on the window. Order differs from the numbering because it cannot return.
- Footer: `BOOTTEST DONE fails=<n> mhz=<CPU PLL setup_0 decode> uart_drops=<n>`; then parks in WFE. **Reset the box afterwards.**
- Any exception prints `EXC vec esr elr far` (core0) or lands in the mailbox (cores 1-3).

## Memory map

- `0x02100000` image + bss + stacks (< `0x02600000`); `0x02600000` EL2 tables; `0x02800000` EL1 tables; `0x40000000` +64 MiB test window.
- Clear of U-Boot (text `0x01100000`, SP `0x05000000`, canary `0x10000000`, mailbox `0x10100000`, relocated high) and the profile load map (uImage `0x02000000`, uEnv `0x0f000000`, dtb `0x1a000000`, initrd `0x20000000`).
- The uImage is placed at `0x02000000` by the loader and `bootm` moves it to `0x02100000`.

## Run recipe (2100 MHz, one shot)

`bootcmd` takes a profile from `usb <d>:2 /boot/awto/<profile>/` only for `usb` and `unifi` (everything else reads the wiped SATA SSD). `usb` is the default boot, so it must not be overwritten. Use the `unifi` slot (the running root is the USB SSD p2, so `stage` writes straight there).

1. `./dev.py boottest-build`
2. `./dev.py boot-next status`: bootcmd must be in sync (has the `unifi` usb branch, #383); else `./dev.py boot-next sync-bootcmd`.
3. Stage (replaces `/boot/awto/unifi`; restage the UniFi profile afterwards):
   `./dev.py boot-next stage unifi --uimage tmp/boottest/boottest-kernel.uimg --dtb tmp/ea16.dtb --initrd tmp/boottest/initrd --bootargs 'earlycon'`
4. `./dev.py boot-next unifi` (sets `bootonce`), then `./dev.py boot-next cpu 2100 --l2 3,3 --reboot` (sets `cpu_mhz_once`/`l2_lat_once`; the ssh wait at the end times out: expected).
5. Watch `tmp/logs/unvr-console.log` (or `./dev.py console-attach`). Repeat with `cpu 2000` for the comparison; S0 numbers and per-stage `t=` are directly comparable.
6. No profile change needed: the kernel-type image goes through the unchanged `bootm 0x02000000 0x20000000:size 0x1a000000` (dtb is only fixed up, never read by the payload).

`go` variant (U-Boot's MMU/caches stay on, like awto-uboot itself): copy `boottest.bin` to the root, then at `awto-nas#`:
`usb start; ext4load usb 0:2 0x02100000 /boot/boottest.bin; go 0x02100000`.

## Untested on hardware / known risks

- Everything except the S1/S4 kernels (host + qemu-user) is unrun: no `qemu-system-aarch64` here. S8 (GIC, WFI, IRQ handler) has only been built.
- S8 assumes the GIC is not left Group-0-only by firmware; handler also drains `ICC_IAR0` for that case. If `ICC_SRE_EL2` will not take SRE, S8 FAILs at step 1.
- S8 clears `HCR_EL2` bits only via S5 (`HCR_EL2 = RW`), so IMO/FMO stay set for S8 repeats.
- S7 hangs (last line `S7 var X`) if the event stream does not wake WFE; core0 has no fallback waker.
- `CPUECTLR.SMPEN` on cores 1-3 is only written when `ACTLR_EL2[1]` allows it.
- CNTFRQ is taken as-is (`TIMER_HZ_OVERRIDE` param if U-Boot left it at the strap value); ms figures and S0 baud ratio depend on it.
