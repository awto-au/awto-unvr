# U-Boot 10G tftp ~5 s stall: SOLVED 2026-12-09 (#408)

- **Symptom:** `tftpboot` over the 10G port ran 248 KiB/s (one 5 s stall) in ~20-80 % of runs, else ~35 MiB/s. Same on `dhcp` (BOOTP 1-5 unanswered) and 1G.
- **Root cause: every eth `start()` re-ran the full bring-up (FLR, SFP/SerDes init, `al_eth_mac_config` with its PCS reset + mux/clk writes).** Each re-init glitched TX; the upstream switch re-converged (STP TCN seen on sw1 `lan5` per stalled run, `dmesg | grep tcn`), dropping frames ~4.5 s. U-Boot's 5 s ARP/tftp retry then fired. Not an RX/TX ring bug.
- **Fix:** FLR, SFP check, SerDes init and `al_eth_mac_config` run once per boot (`hw_cfg_done`); later starts only re-init UDMA queues + rings. Result: 0 stalls in 150 back-to-back tftpboots (warm) and 30 cold (first activation + 29 more); dhcp bound in 100 ms.
- **Evidence that led here (2026-12-09, tools: `scripts/uboot-tftp-loop.py`, sw1 TCN count, host `dumpcap` on enp7s0):**
  - Wire capture: box sends nothing for ~5 s after start, then RRQ/ARP at +5 s; transfer itself takes 26 ms. Stall = 1 lost first frame + retry, not a slow transfer.
  - Stalled run <=> sw1 `lan5` `received tcn bpdu` +1 (5 stalls of 6 runs <=> 5 TCNs). Fast runs: no TCN.
  - MAC counted frames out (`ifOutBroadcast`) that never reached the host: lost after the MAC.
  - PCS latched link status (clause 45 stat1/baser1) identical in all 101 runs: box RX lock never dropped.

## #408 leads, all tested

| Lead | Verdict |
|---|---|
| RX drop in MAC/EC/UDMA | No. `sw == ec_rxf_in == udma0 in/out` every run; `drop_q_full`/`drop_sop` 0; no FCS/pause counters |
| RX descriptor doorbell before flush (stale descriptor prefetch) | Real ordering bug, fixed as hardening; stalls unchanged |
| RX buffer invalidated before completion (stale-line read) | Real hazard, fixed as hardening; no DATA block-number anomaly ever seen, stalls unchanged |
| RX ring starved at stall | No. At stall `rcrhp == next_cdesc`, `rdcp`..`rdrtp` = 4 free buffers |
| Multi-desc / error RX | No. No `ndesc != 1`, no `AL_ETH_RX_ERROR` in any run |
| tftp window / block size | Not applicable: `TFTP_WINDOWSIZE=1`, blocksize 1468, lockstep |
| Host NIC ARP flux (3 NICs answer for .30, `arp_ignore=0`) | Real on the dev host; not the cause (stalls vanished with the driver fix, host unchanged) |
| FLR alone | Not sufficient: skipping only FLR left 2-9 stalls / 100 |
| SFP check + SerDes EQ re-apply alone | Not sufficient: skipping them left 9 / 100 |
| Link bounce seen by box PCS | No. PCS latched status clean in all stalled runs; bounce is on the switch side of our TX |

## Hardening not done

- tftp timeout (`CONFIG_NET_RETRY`/`tftptimeout`) left at upstream default: it was not the fix.

# U-Boot al_eth 10G TX: SOLVED 2026-12-09 (#407), history below (#253)

- **Root cause: U-Boot hardcoded `rev_id = AL_ETH_REV_ID_2` for both ports; the 10G function is PCI rev 3** (1G is rev 2).
- The HAL's `rev_id > AL_ETH_REV_ID_2` branch in `al_eth_mac_config()` (10GbE_Serial) brings up the MAC<->EC async FIFO (`gen_v3.tx_afifo_cfg_*`, `afifo_ctrl`, ...). Never ran, so TX sat in the EC forwarder (`tfw_out=0`) and no completion arrived.
- Found by diffing the Linux regdump header (`mac_mode=3 rev=3`) against U-Boot's constructor, then `lspci` rev 03.
- Fix: `a543d0b`, read `PCI_REVISION_ID` per port. Proof: `tmp/logs/uboot-10g-tx-fixed-20261209.log` (ping + 2x tftpboot over 10G, `tfw_out == tfw_in == tmi_out_to_mac`, no timeout or stop failure).
- Lesson: every "identical to Linux" comparison above used the same HAL with a different `rev_id` input; compare inputs, not just register values.
- The sections below are the history of the dead ends; the "Not yet tested" list is obsolete.

# (history) U-Boot al_eth TX: what is ruled out, and what is not (#253)

**Read this before touching snoop, SMCC, axcache, ROB, cache maintenance, FLR or
buffer placement in `uboot-port/drivers/net/al_eth/`.** Snoop alone has been
tested five separate times across three sessions. Three commits each claimed to
be "THE TX-completion fix" and all three failed: `92f5706` (cache), `092fcde`
(FLR), `d69b711` (snoop). Do not add a fourth without a real `tftpboot`.

Scope: the 10G port (`alu_eth_10g`, PCI 1c36:0002) in **our U-Boot**. The 1G is
fixed (`30e7c65`, RGMII_ID — it was never a TX bug). Linux drives both ports at
line rate, so the silicon is good and the delta is our U-Boot code.

Current signature (2026-10-13, build `awto-a65d476-dirty`):

```
alu_eth_10g: TX completion timeout: 1 descs left after 13 us (limit 13 us, 342B @ 10000 Mbps)
alu_eth[timeout]: m2s.state=00000001 tx0 drhp=40000001 drtp=40000001 dcp=40000001 crhp=40000000 qpkt=00000001
alu_eth[axi-rd-err]: attr=00000000 addr_to=0 comp_err=0 comp_to=0 ... (all zero)
[eth tx] warn: dma state didn't change to Disable, engine still Normal (not quiescent)
alu_eth_10g: al_eth_adapter_stop failed: -110
```

`drhp == drtp == dcp` all advance, `crhp` never does. **The engine consumes the
descriptor and never retires it.** Every AXI error register is zero.

The one discriminator against a working Linux: `tcrhp` tracks `tdcp` there
(`0x40000022` -> `0x40000025` with traffic) and never leaves `0x40000000` here.
`q_tx_pkt=1` is NOT a symptom — Linux reads 1 on a port doing 10 Gbit/s.

**The 10G's BAR is `0xfe040000`; `0xfe000000` is the 1G.** Two "all zeros"
readings on 2026-10-13 were the 1G's idle ring, read by mistake.

## Ruled out — do not re-test

| Hypothesis | Verdict | Evidence |
|---|---|---|
| **SMCC snoop** | No. Tested 5x: added (`d69b711`), removed (`d4f176a`), swept 0x0/0x1/0x3 on the 1G ("all abort identically"), live `setpci` diff vs working Linux (byte-identical), bundles 1-3 unwritten to match Linux (identical failure). | `d69b711`, `d4f176a`, `d41ed23`, `30e7c65`, #253 2026-10-13 |
| **axcache** (`0x220`) | No. `0x3ff`, identical to the working AHCI and to live Linux. Never swept to another value — the claim is match-not-sweep. | #90 body, `d41ed23`, `30e7c65` |
| **ROB** (`0x240`) | No, and this one has a negative control: al_ssm reads `0x00010001` (read+write ROB enabled) **by hardware reset default with zero driver config**, and `iodma` hangs too. ROB was never the gate. | `eth-tx-abort.md` 2026-08-24 |
| **Cache maintenance** | No, structurally: `al_udma_cdesc_get_all()` reads the completion head from the **`crhp` register**, not DRAM. Cache state cannot affect a TX completion. Also covers stock's `CONFIG_SYS_DCACHE_OFF`. | `30e7c65` |
| **Low-DRAM buffer placement** | No. Ring pinned low, `drbp` confirmed live, still hangs. Kept because it matches stock/iodma — *necessary-not-sufficient at best*. See the warning below. | `d41ed23`, `02b723b` |
| **FLR** | No, and this is now the best-evidenced elimination on the 10G: `want_flr = false`, rebuilt, SSD-chainloaded, **byte-for-byte the same failure**. Also tested both directions on the 1G in Aug. | #253 2026-10-13; `02b723b` |
| **`al_unit_adapter_init` stub** | No. Replicated on hardware (still hangs), then disproven structurally: Linux's *working* al_ssm never sets `.unit_adapter`, al_eth's Linux HAL has no such field, and the string does not exist anywhere in the vendor stage-3 binary. | `d41ed23`, `eth-tx-abort.md` |
| **AXI error tracking** (are we just not seeing it?) | No. Enabled live, re-ran the failing transfer: error attributes and latched fail-address **stayed all-zero**. The read is never answered at all, not merely unmonitored. | `eth-tx-abort.md` 2026-08-24 |
| **tgtid / tgtaddr misrouting** | Not programmed for eth in ours *or* stock; disabled = raw pass-through, cannot misroute. | `eth-tx-abort.md` |
| **UDMA submaster cfg / ostand** | Benign reset defaults, identical to stock. `al_udma_m2s_axi_set` is never called for rev_id 2 in ours or stock. | `eth-tx-abort.md` |
| **Queue-init vs state-set ordering** | Disproven from vendor's own *working* `iodma` source, which uses our order, not Linux's. | `eth-tx-abort.md` |
| **UDMA HAL vintage/drift** | Per-line diff vs al_ssm: byte-identical bodies. Then 8 UDMA HAL functions matched at register-write level against the Ghidra decompile of the real vendor binary. | `eth-tx-abort.md` |
| **Kernel PCIe host-bridge doing something extra** | All 298 lines of `pcie-al-internal.c` read: exactly 3 register writes (SMCC SM0, SM1-3, APP_CONTROL). No ATU, no stream-ID table, no IOMMU. `board_late_init()` already replicates it. | `eth-tx-abort.md` |
| **eth-specific** | No. `iodma` on al_ssm (a different al_udma) reproduced the identical signature. | `eth-tx-abort.md`, `156c8d6` |
| **Hardware / Linux affected** | No. Linux: 10G at 9.38 Gbit/s, `tx_errors 0`, `tx_dropped 0`. | #234, `issue-reconciliation.md:150` |
| **TX completion ring present** | Was a real delta — Linux passes `cdesc_base = NULL` for TX (`al_eth_main.c:3073`). Fixed (6a384f8): `tcrbp=0`, `comp_cfg=00000002` now match. **Did not fix TX.** | #253 2026-10-13 |
| **Descriptor `INT_EN` / `NO_SNOOP_H`** | No. A/B'd separately and together; word 0 top byte now `0x9d` = Linux's. Identical failure. Also settles the NO_SNOOP contradiction: makes no difference on this path. | #253 2026-10-13 |
| **Descriptor ring base vs write address** | No mismatch. All four addresses agree on both ports (`desc_block`, `desc_base`, `desc_phy_base`, `tdrbp`). The claimed mismatch was a cross-port read. | #253 2026-10-13 |
| **SFP media (DT says DAC, module is optical `FS SFP-10GSR-85`)** | Real DT defect (#237), inert here: `dac`/`dac_len` only reach the board-params scratchpad, never SerDes EQ. U-Boot applies optic EQ unconditionally. | #253 2026-10-13 |
| **`al_eth_mac_start()` return** | Returns 0 — `alu_eth_core.c:394` already logs a failure and none appears. | #253 2026-10-13 |
| **Flow control absent** | Cannot block TX. `q_pause_0` is a mask that *enables* pause-on; reset default 0 = never paused. | #253 2026-10-13 |
| **Scheduler / DWRR / rate limiter** | Neither driver configures it; both at reset defaults, and Linux's dump matches ours. `EN_PREF\|EN_SCHEDULING` set by the shared `al_udma_q_enable()`. | #253 2026-10-13 |

### The one argument that survives re-reading

Both ports program **byte-identical** values in this entire register group, and
one works in U-Boot while the other does not:

| offset | 00:01.0 (1G, works) | 00:02.0 (10G, fails) |
|---|---|---|
| SMCC[0x110] | `00000003` | `00000003` |
| SMCC[0x130/0x150/0x170] | `00000000` | `00000000` |
| CONF_2[0x114] | `00000000` | `00000000` |
| axcache[0x220] | `000003ff` | `000003ff` |
| ROB[0x240] | `00010001` | `00010001` |

Read with `setpci` on a Linux doing 10 Gbps, 2026-10-13. **This register group
cannot be the discriminator** — even a perfect match with Linux would not
distinguish the two ports. Prefer this framing over "byte-identical to Linux",
which invites the rebuttal "but we write bundles 1-3 and Linux does not" (that
rebuttal was acted on 2026-10-13; identical failure).

## Retracted evidence still quoted elsewhere

- **"AHCI DMA works on the same fabric, so the fabric routes DMA."** Retracted:
  `uboot-port/drivers/ata/ahci.c` is the *generic* U-Boot AHCI driver with zero
  al_udma references — a structurally different master. It was never good
  evidence either way. **#90's and #234's bodies still carry the un-retracted
  version, and both are closed**, so the correction is not visible there.
- **"The al_udma master cannot reach DRAM at any address" (`02b723b`).** Rested
  on the AHCI comparison above and on a 1G diagnosis `30e7c65` disproved. The 1G
  now tftpboots at 4.2 MiB/s *through that same master*, so it demonstrably does
  reach DRAM. See the code warning below.
- **"Leading hypothesis: FLR wipes board params."** Dead as of 2026-10-13. Still
  asserted in `docs/issue-clusters.md`, #323 step 2, `issue-reconciliation.md:147`
  and `docs/agent-memory/eth-udma-tx-hang.md`.

## Contradictions live in the code right now

- **`alu_eth_core.h:57-59` / `alu_eth_core.c:50-52`** assert "the al_udma master
  decodes only the LOW window" as fact. The measurement cited proved low
  placement does **not** fix the hang; `d41ed23` was honest ("likely
  necessary-not-sufficient"). High-DRAM placement has never been tested on the
  *working* 1G to see whether the restriction exists at all.
- **`alu_eth_core.c:415` sets `AL_ETH_TX_FLAGS_NO_SNOOP`** because "the fabric
  never answers the snoop", while `alu_eth_unit_adapter_setup()` 80 lines earlier
  programs `SNOOP_OVR | SNOOP_EN` on all four sub-masters. Two mutually
  exclusive theories of the fabric, both shipped. al_dma concluded the opposite
  (`3b2b44a`, "drop NO_SNOOP (#23)", recorded as a hardware fact). NO_SNOOP is
  probably cargo from the `d69b711` -> `d4f176a` thrash and has not been
  re-tested since the `0x2222`-ABORT model collapsed.
- **`alu_eth_core.c:163-164`** cites "the same settings the working AHCI uses on
  this fabric" — the retracted appeal above. That comment sent a session down
  this dead end on 2026-10-13.

## The wire test: run once, on deleted code, verdict not trustworthy

`scripts/uboot-eth-wire-test.py --port 10g` **was** run, 2026-09-05 07:44
(`tmp/logs/uboot-eth-wire-test.log`):

```
VERDICT: 0 frame(s) from 74:ac:b9:41:a8:12 on the wire -> TX NEVER LEAVES THE MAC
```

The 1G control in the same log worked (`9 frame(s) ... TX REACHES THE WIRE`), so
the harness is sound. But the verdict has three unrecorded caveats:

1. It captured on `enp7s0`, whose relevance to the 10G's L2 path was never
   established — and #170 proved an interface that answers does not tell you
   which port carried the traffic. "0 frames" may mean "wrong listener".
2. It ran the since-**deleted** `al_eth_dm_10g` driver. Per #253 2026-10-09:
   "no measurement on this issue has ever exercised the code that would now fail."
3. It predates the `crhp` discovery. "0 frames on the wire" plus "descriptor
   consumed" is a genuinely interesting combination nobody has reconciled.

The unqualified verdict has been requoted twice since. A do-not-re-test entry
built on it would be worse than none. **Re-run it on current code with a capture
interface verified to be on the 10G segment.**

Also: the script is not registered in `dev.py`, so browsing commands will not
find it.

## Not yet tested — where to go next

Everything UDMA-side now matches a working Linux: descriptor, ring, queue
config, scheduler state. The remaining difference has to be downstream.

1. **EC TX-side registers.** We replicate only the EC's RX forwarding
   (`alu_eth_rxfwd_config()`, #234). `tcrhp` not advancing means the EC/MAC
   never signals the UDMA that a packet left. Diff `ec_regs_base` TX blocks
   between Linux and U-Boot — the last unexamined block in the datapath.
2. **TPE/TFW counters.** `ec_tpe_in_tx_pkt` / `ec_tfw_in_tx_pkt` etc.
   (`al_eth_main.c:5124-5128`) say whether a packet ever *entered* the EC.
   Zero on a transmit attempt localises the fault precisely. U-Boot has no
   dump of these; add one.
3. **Re-run the wire test** on current code with the capture interface verified
   to be on the 10G segment (see above).
4. **Cold boot vs chainload.** Every measurement has been chainloaded.

## The TX bound is too tight (diagnostic quality, not the cause)

`limit 13 us` is reached at 13-14 us. `ALU_ETH_TX_DMA_ALLOW_US = 10` is labelled
in-tree as "an unmeasured estimate (#226)" (`alu_eth_core.c:38`). It correctly
replaced #226's ~8000x bound, but 1.0x the theoretical minimum makes a genuine
failure indistinguishable from a slow completion. It omits descriptor fetch and
completion writeback, which dominate at 342 B. Derive as wire time + measured
per-descriptor overhead, then 1.25x, and print all three terms.

This does not change the diagnosis: `crhp` never advances at all.

## Where else this is written

- `docs/agent-memory/eth-udma-tx-hang.md` — the previous canonical list, right
  structure, stale since 2026-09-05, referenced by nothing. Superseded by this file.
- `docs/eth-tx-abort.md` — the deepest evidence base (vendor Ghidra, HAL diffs,
  al_ssm cross-check, the SMCC sweep) but titled for the **1G** and **#90**, both
  closed, and built on an `m2s.state=0x2222` ABORT model that no longer occurs.
  Read it for the Aug evidence, not for the current diagnosis.
- #253 — the issue. Its body's "do not re-test" list is correct but unsourced.
