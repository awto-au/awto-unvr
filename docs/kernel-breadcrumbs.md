# Kernel early-boot breadcrumbs (#29)

Find the last early-boot step Linux reaches at 2100 MHz (dies ~84 ms after "Starting kernel").

## What
- Kernel branch `awto-breadcrumb` in the linux-v7.4-rc5 worktree (local, off `unvr/port-7.4-rc6`).
- `CONFIG_AWTO_BREADCRUMB` (arm64 Kconfig.debug, depends on ARCH_ALPINE). Off = normal build unchanged.
- One char per step, polled straight to UART0 phys `0xfd883000` (16550, shift 2, LSR `+0x14`).
- Each char: wait THRE, write, wait TEMT (on the wire before returning). Poll bound = cntfrq/667 (~1.5 ms; FIFO 16 x 10 bit / 115200 = 1.4 ms +10%); on expiry it sends anyway.
- Independent of earlycon/baud-clock state: the UART divisor stays whatever U-Boot left.

## Mechanism
- asm (`bc 'X'`, `bc_cpu`; `asm/breadcrumb.h`): MMU off, then through the **init idmap**, which has an extra identity device-memory page for the UART (`pi/map_range.c`, +4 idmap pages).
- C (`bc_putc`, `arch/arm64/kernel/breadcrumb.c`): uses the idmap address until `bc_map()` (right after `early_fixmap_init()`), then fixmap slot `FIX_BREADCRUMB`.
- Secondary CPUs: asm letters are MMU-off only (idmap_pg_dir has no UART page); C letter after `cpu_uninstall_idmap()`.

## Letter map
| Letter | Where |
|---|---|
| `A` | `primary_entry` first insn (MMU state as left by U-Boot) |
| `C` | after `__cpu_setup` |
| `D` | `__primary_switch`, just before `__enable_mmu` |
| `E` | right after `__enable_mmu` (MMU on, idmap) |
| `F` | after `__pi_early_map_kernel` (kernel mapped/relocated) |
| `G` | `__primary_switched` entry (virtual VBAR not yet set) |
| `H` | `start_kernel` entry |
| `I` | after `setup_arch` |
| `J` | after `mm_core_init` |
| `K` | after `sched_init` |
| `L` | after `init_IRQ` |
| `M` | after `time_init` |
| `N` / `n` | before / after `local_irq_enable` |
| `O` | before `rest_init` |
| `P` | `kernel_init` entry |
| `S<d>` | secondary `secondary_startup`, `<d>` = MPIDR Aff0 |
| `u<d>` | `secondary_start_kernel`, `<d>` = cpu number |
| `X<hh>` | EL1h sync exception, `<hh>` = ESR EC in hex |

- Secondary letters from different CPUs can interleave.
- Silence after letter L = hang between L and the next letter (e.g. `A` only = died before MMU).

## Build
- Out dir `tmp/refs/build-out-fedora-breadcrumb/kbuild` (perf `.config` + the option); perf out dir untouched.
- Cmd and artifacts: see #29 comment. `Image` + dtb only, no modules (release string unchanged from perf so perf modules still match).
