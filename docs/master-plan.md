# Master plan — UNVR as a NAS

End state: **Fedora NAS on the UNVR**, booting through a stable
stock-U-Boot -> awto-uboot -> awto-uefi chain, on bleeding-edge mainline.

Strategy owner: Dan. This doc is the spine; `porting-roadmap.md` is the
kernel-port detail under phase 2.

## Phases

| # | Phase | State |
|---|---|---|
| 1 | Hardware understood, drivers working | mostly done |
| 2 | Bleeding-edge mainline Linux + Fedora userland, stable on the box | **current** |
| 3 | Boot chain stable: stock U-Boot -> awto-uboot -> awto-uefi | partial |

- TrueNAS port dropped 2026-12-12 (Dan); code in `debris/code/truenas/`, docs in `debris/docs/truenas/`.

## Phase 2 — mainline + Fedora (current)

- Kernel tracks torvalds HEAD directly, not a stable base. Currently
  **7.3.0-rc6**, 8 carried commits replayed on each pull-forward.
- Userland: Fedora 44 on the SSD. Deploy = `publish-fedora` + `deploy-ssd`
  (scp, not a flash).
- 9 OOT `al_*` modules. Shared HAL in `modules/al_hal/` since #264.
- Done: 10G at line rate, NAND read+write verified, SATA, USB, thermal.
- Open: #182 (al_ssm D-state), #184 (UDP TX hang), #253 (U-Boot 10G TX).

## Phase 3 — boot chain

```
stock U-Boot -> NAND 0x1300000 (awto-uboot, raw, `go`) -> awto-uefi -> Linux
```

- awto-uboot: working, boots the SSD every boot since #216.
- awto-uefi: EDK2 builds and chainloads; **not stable**. #330 asks whether to
  keep, park or drop the track.
- Stock U-Boot is the only stage with working networking, so it is the
  recovery path. `run bootnand` is NOT (#166).
- Forks: `/mnt/2tb/git/github.com/awto-au/{awto-uboot,awto-uefi}`.

## Why this governs disk retention

`/mnt/2tb/unvr-port-refs/` is 62 GB. The plan decides what earns its space:

| keep | why |
|---|---|
| `UBNT-source-code` 2.6G | GPL drop + working 4.1.37 kernel. Irreplaceable |
| `linux-v7.3-fresh` (store worktree) | the mainline reference every audit diffs against |
| `urnvr-kernel-4.19.152` (store worktree) | vendor's later NAND driver (#268 model) |
| `linux-qnap-tsx32x` (store worktree) | Alpine V1 reference |

Store worktrees cost a checkout only; objects are shared (#350).
| `edk2` 1.1G, `u-boot-v2026.07` 738M | phase 3 references |
| `build-out-fedora` 5.4G | the live build output |

Retired 2026-10-13 to `/mnt/2tb/wastebasket/` (derived artifacts have no
legacy; GB-scale so wastebasket, not `rm`): 35.0 GB of stale `build-out-*`
from Aug-Sep, and 8.2 GB of superseded mainline trees (6.12, v6.18,
v6.18.44, v7.1.8). Refs 62 GB -> 20 GB. `scripts/reclaim-stale-buildouts.py`,
dry-run by default.

## Upstream trees: one mirror, many branches

**Never clone a kernel.** All Linux trees are worktrees of the one machine
Linux store (#350, [kernel-rebase.md](kernel-rebase.md#linux-store-350)):

- Remotes: `torvalds`, `next`, `stable` (point releases such as `v7.1.8`),
  `qnap`, `urnvr`, `awto` (our fork). Another version is a
  `git worktree add` away; `./dev.py kernel-store checkout`.
- Why: single-version clones cost a full object store each; the store holds
  every version once.
- U-Boot has its own machine store; this repo still uses the
  `u-boot-v2026.07` ref tree.

`tmp/refs/` otherwise keeps trees that are NOT plain upstream clones:
extracted vendor drops, the UBNT GPL source, and the live `build-out-fedora`.
