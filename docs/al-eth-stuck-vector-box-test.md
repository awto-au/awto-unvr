# al_eth stuck-vector watchdog: box test (#379, not yet run)

Code: `al_eth_check_for_stuck_vectors()` in `modules/al_eth/al_eth_main.c`, called from `al_eth_rx_watchdog` (1 s).

## Test
- Preconditions: `./dev.py boot-id snapshot`; port up and idle; `./dev.py verify-versions` clean.
- Mask one idle rx vector: set bit q in primary group B `int_mask_grp` (`udma_base` + `gen.interrupt_regs.main_iofic.ctrl[1].int_mask_grp`).
  - Write it with a single 32-bit `devmem` read-modify-write.
  - Do not use `scripts/mmio-dump/` on a mapped region (dual-mapping crash).
- Expect within ~2-3 s: `dmesg` shows `rx queue q: vector masked with no poll pending, polling to recover (stall 1)`; mask bit reads back clear.
- Under `iperf3` load on that port, the line must also recover (rx traffic resumes on queue q).
- Idle repeat for a tx vector (group C) the same way.
- Pass: warning once per injected stall, no warning in a 10 min loaded run with nothing injected (false-positive check), `boot-id check` = 0.

## Not covered
- Barrier and mgmt-drain fixes have no hardware repro; source-shape tests only (`tests/test_al_eth.py`).
