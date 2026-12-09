# Annapurna Labs Alpine V2 SSM Crypto Engine Driver

Out-of-tree Linux kernel module for the Alpine V2 SoC hardware crypto accelerator
(SSM = Security Services Module). Provides hardware-accelerated AES encryption for
dm-crypt/LUKS, registered via the Linux kernel crypto framework.

## Hardware

- **PCI device:** vendor 0x1c36, device 0x0022, class 0x100000
- **BAR 0:** UDMA registers (128KB at 0xfe080000)
- **BAR 4:** Application/crypto registers (64KB at 0xfe0a0000)
- **SoC:** Annapurna Labs (Amazon) Alpine V2 (aarch64)

The SSM crypto engine supports:
- **AES-128/192/256** in ECB, CBC, CTR, CCM, GCM, XTS modes
- **3DES** in ECB, CBC modes
- **SHA-1, SHA-2** (256/384/512), **SHA-3** (224/256/384/512)
- **MD5** (legacy)
- **GMAC**, CRC-8/16/32
- **LZ77/LZSS/LZ4/Deflate** compression (V3 only)

This driver currently registers:
- `xts(aes)` — AES-XTS (used by dm-crypt default)
- `cbc(aes)` — AES-CBC (used by dm-crypt legacy)

## Architecture

```
dm-crypt / LUKS
       |
   Linux crypto API  (crypto_register_skciphers)
       |
   al_ssm_main.c     PCI driver + crypto framework glue
       |
   AL HAL SSM         al_hal_ssm_crypto.c  (DMA prepare/action/complete)
       |               al_hal_ssm_crypto_cfg.c (SA configuration)
       |               al_hal_ssm.c  (DMA init, register mapping)
       |
   AL HAL UDMA        al_hal_udma_main.c, al_hal_m2m_udma.c
       |               (Unified DMA engine, shared with Ethernet and RAID)
       |
   Hardware           SSM crypto engine at PCI 0000:00:04.0
```

## Building

```bash
# Cross-compile for Alpine V2 (aarch64)
make KDIR=/path/to/linux-6.12-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu-

# Install
make KDIR=/path/to/linux-6.12-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- modules_install

# Or copy manually
scp al_ssm.ko root@10.0.0.1:/lib/modules/$(uname -r)/extra/
ssh root@10.0.0.1 depmod -a
```

## Loading

```bash
modprobe al_ssm

# Verify registration
cat /proc/crypto | grep -A5 "xts-aes-al-ssm"
# Should show:
#   driver       : xts-aes-al-ssm
#   module       : al_ssm
#   priority     : 250
#   type         : skcipher

```

## Who can reach it

- Priority: see the Performance section; the generic name resolves to the highest.
- AF_ALG cannot reach it on kernels >= 7.2: it allocates with
  `AF_ALG_CRYPTOAPI_MASK` (`include/crypto/if_alg.h`), which excludes
  `ASYNC | KERN_DRIVER_ONLY | ALLOCATES_MEMORY` (#267). fscrypt masks `ASYNC` out too.
- dm-crypt reaches it (`drivers/md/dm-crypt.c:2307`, mask `ALLOCATES_MEMORY` only).
  Hence the driver allocates nothing per request and does not declare that flag:
  declaring it would hide the engine from dm-crypt.
- Needs `CONFIG_DM_CRYPT`; `scripts/build-linux-fedora.py` forces it to `=m`.
- Software fallback (same-name synchronous tfm, `CRYPTO_ALG_NEED_FALLBACK`) takes:
  XTS with a partial last block, requests over `AL_SSM_MAX_DATA_SIZE`, requests that
  need more than `AL_SSM_MAX_DATA_BUFS` descriptors, failed DMA mappings.
  `devlink health diagnose ... reporter ssm` counts them as `fallback`.
- Rejected with `-EINVAL`: CBC length not a multiple of 16, XTS length under 16.

## Submit and completion path (#412)

- One submission channel per UDMA queue (`queues=` 1..4, default 4): own `chan->lock`, ring, pending list, backlog, poll timer, interrupt. A request uses the queue of the CPU that submitted it and completes there.
- `al_ssm_prepare` (outside the lock): DMA maps, SA/IV, the full HAL transaction. Locked section: write descriptors, publish.
- Doorbell: rung at once when the queue is idle, else after `AL_SSM_DB_BATCH` (8) requests, else by the poll timer (`poll_us`, 20). `submitted / doorbells` in devlink = batch size.
- Inline spin (`inline_poll_us`, 50): only a request that is alone on its queue spins; any other returns `-EINPROGRESS`.
- Completion: any submitter reaps first; the soft hrtimer polls while work is outstanding; `use_irq=1` adds the per-queue MSI-X completion (entry 3+q, IOFIC group B bit q), then the timer is a `safety_poll_us` net.
- A request that is not completed inline always has the timer armed (6cf8d34: nothing else would complete it).
- devlink counters: `submit_ns`, `lock_wait_ns`, `spin_ns` (totals; divide by `submitted`), `inline_done`, `async`, `doorbells`, `irqs`.

## Diagnostics (devlink)

Requires `CONFIG_NET_DEVLINK=y` — selected by `ARCH_ALPINE`
(`arch/arm64/Kconfig.platforms`) because it has no Kconfig prompt of its own
and an out-of-tree module cannot select it. Verified in
`scripts/build-linux-fedora.py`.

```bash
devlink health show                                   # find the pci/<bdf> handle
devlink health diagnose pci/0000:00:04.0 reporter ssm
devlink health dump show  pci/0000:00:04.0 reporter ssm   # auto-captured at first fault
devlink dev info pci/0000:00:04.0
```

- `#182` signature: `in_flight` stuck non-zero while `poll_cycles` climbs —
  the engine took work and never completed it. `rx_hw_comp_head` vs
  `rx_next_cdesc_idx` separates "hardware never completed" from "driver never
  consumed".
- Faults (`submit`, `completion`, `stall`, `dma allocation`) mark the reporter
  errored and bump its error count; al_dma exposes the same counter names
  under reporter `dma`.

## dm-crypt / LUKS Usage

Once loaded, dm-crypt automatically uses the hardware engine:

```bash
# Create LUKS volume with AES-XTS (hardware accelerated)
cryptsetup luksFormat /dev/sda1 --cipher aes-xts-plain64 --key-size 256

# Open
cryptsetup luksOpen /dev/sda1 secure_data

# The /dev/mapper/secure_data device now uses hardware AES
```

## Notes

- Ubiquiti firmware has `# CONFIG_AL_SSM_PCIE is not set` — the crypto engine
  is present but disabled in stock firmware. This driver enables it.
- The SSM and DMA/RAID engines share PCI device ID 0x0022 but have different
  class codes: 0x100000 (crypto) vs 0x010400 (RAID).
- Whether the engine beats ARM64 CE is unmeasured: every `bench-all` crypto
  figure before #267 was a CE number. Use `bench-all.py --ssm`.

## Source

- **HAL code:** From [delroth/alpine_hal](https://github.com/delroth/alpine_hal)
  (GPLv2 dual-licensed by Annapurna Labs Ltd.)
- **Driver glue:** Written for kernel 6.12 LTS
- **UDMA infrastructure:** Shared with al_eth (Ethernet) driver

## License

GPL-2.0 (HAL code is dual-licensed GPL/Annapurna Commercial; driver glue is GPL-2.0)
