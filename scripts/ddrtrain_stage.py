# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Awto / Daniel Tyrrell
"""Build the DDR retrain SRAM stage (#393) for awto-uboot's `ddrtrain`.

- Freestanding AArch64 binary, linked once per SRAM location (no relocation).
- Sources: uboot-port/board/annapurna/alpine/al_ddr/ (HAL) + al_ddr/ddrtrain/ (stage).
- Output: <objdir>/ddrtrain_stage_{eth,ll}.bin, .incbin'd by al_ddr/ddrtrain_blob.S.
- Called by scripts/uboot-build.py before the U-Boot make.
"""

from __future__ import annotations

import lzma
import shutil
import struct
import subprocess
from pathlib import Path
from typing import Callable

REPO = Path(__file__).resolve().parent.parent
AL_DDR = REPO / "uboot-port/board/annapurna/alpine/al_ddr"
STAGE_SRC = AL_DDR / "ddrtrain"
SHIM = REPO / "uboot-port/drivers/net/al_hal_shim"
CONTRACT = REPO / "hal/al_hal_plat_contract.h"
CROSS = "aarch64-linux-gnu-"

# name -> (link base, byte budget). al_hal_iomap.h:74-85 (eth unit 0 = 416 KiB).
LOCATIONS = {
    "eth": (0xF2200000, 416 * 1024),
    "ll": (0xF2000000, 256 * 1024),
}
STACK = 12 * 1024  # SRAM budget: stage + packed U-Boot + agent snapshot share 416 KiB
HDR_MAGIC = 0x54445741  # ddrtrain_params.h DDRTRAIN_HDR_MAGIC

# Generic HAL headers copied next to the stage shim: quoted includes search the
# including file's directory first, so in place they would pick up U-Boot's shim.
SHIM_COPIES = ("al_hal_common.h", "al_hal_types.h", "al_hal_reg_utils.h")

HAL_SRCS = (
    "al_hal_ddr_init_alpine_v2.c",
    "al_hal_ddr_alpine_v2.c",
    "al_hal_ddr.c",
    "al_hal_sys_fabric_utils.c",
)
STAGE_SRCS = ("start.S", "stage.c", "stage_lib.c", "lzma_dec.c")

CFLAGS = [
    "-O2",
    "-g0",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-tree-loop-distribute-patterns",  # no memset/memcpy calls from loops
    "-nostdinc",
    "-fno-pic",
    "-fno-pie",
    "-fno-delete-null-pointer-checks",  # the agent snapshot is DRAM address 0
    "-fno-stack-protector",
    "-fno-common",
    "-ffunction-sections",
    "-fdata-sections",
    "-mgeneral-regs-only",
    "-mstrict-align",  # MMU off: data is Device memory, unaligned access faults
    "-march=armv8-a",
    "-Wall",
    "-Werror",
    # vendor HAL: same relaxations as al_ddr/Makefile
    "-Wno-unused-variable",
    "-Wno-unused-but-set-variable",
    "-Wno-unused-function",
    "-DAL_DEV_ID_ALPINE_V1=0",
    "-DAL_DEV_ID_ALPINE_V2=1",
    "-DAL_DEV_ID_ALPINE_V3=2",
    "-DAL_DEV_ID_ALPINE_V4=3",
    "-DAL_DEV_REV_ID_V2=0",
    "-DAL_DEV_REV_ID_V3=1",
    "-DAL_DEV_REV_ID=AL_DEV_REV_ID_V2",
    "-DAL_DEV_ID=AL_DEV_ID_ALPINE_V2",
]

# Wall-clock cap per compiler/linker call: the largest unit (the 178 KB DDR init
# source) compiles in a few seconds here; 120 s = generous backstop under load.
TOOL_TIMEOUT_S = 120


def _run(cmd: list[str], log: Callable[[str], None]) -> None:
    log("ddrtrain: " + " ".join(cmd))
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=TOOL_TIMEOUT_S)
    for line in (r.stdout + r.stderr).splitlines():
        log("  | " + line)
    if r.returncode:
        raise RuntimeError(f"ddrtrain stage build failed: {cmd[0]} rc={r.returncode}")


def _gcc_include() -> str:
    out = subprocess.run(
        [CROSS + "gcc", "-print-file-name=include"],
        capture_output=True,
        text=True,
        check=True,
        timeout=TOOL_TIMEOUT_S,
    )
    return out.stdout.strip()


def build(objdir: Path, workdir: Path, log: Callable[[str], None]) -> dict[str, int]:
    """Compile once, link per location. Returns {location: footprint bytes}."""
    inc = workdir / "inc"
    obj = workdir / "obj"
    for d in (inc, obj):
        shutil.rmtree(d, ignore_errors=True)
        d.mkdir(parents=True)
    for name in SHIM_COPIES:
        shutil.copy2(SHIM / name, inc / name)
    shutil.copy2(CONTRACT, inc / CONTRACT.name)

    incs = [
        "-isystem",
        _gcc_include(),
        f"-I{STAGE_SRC}",
        f"-I{inc}",
        f"-I{AL_DDR}",
    ]
    objs = []
    for src in [AL_DDR / s for s in HAL_SRCS] + [STAGE_SRC / s for s in STAGE_SRCS]:
        o = obj / (src.stem + ".o")
        _run([CROSS + "gcc", *CFLAGS, *incs, "-c", str(src), "-o", str(o)], log)
        objs.append(str(o))

    libgcc = subprocess.run(
        [CROSS + "gcc", "-print-libgcc-file-name"],
        capture_output=True,
        text=True,
        check=True,
        timeout=TOOL_TIMEOUT_S,
    ).stdout.strip()

    objdir.mkdir(parents=True, exist_ok=True)
    sizes = {}
    for loc, (base, limit) in LOCATIONS.items():
        elf = workdir / f"ddrtrain_stage_{loc}.elf"
        binp = objdir / f"ddrtrain_stage_{loc}.bin"
        _run(
            [
                CROSS + "ld",
                "-nostdlib",
                "--gc-sections",
                "--no-warn-rwx-segments",
                f"--defsym=STAGE_BASE={base:#x}",
                f"--defsym=STAGE_LIMIT={limit:#x}",
                f"--defsym=STAGE_STACK={STACK:#x}",
                "-T",
                str(STAGE_SRC / "stage.lds"),
                "-Map",
                str(workdir / f"ddrtrain_stage_{loc}.map"),
                *objs,
                libgcc,
                "-o",
                str(elf),
            ],
            log,
        )
        _run([CROSS + "objcopy", "-O", "binary", str(elf), str(binp)], log)
        data = binp.read_bytes()
        magic, _, link, image, mem = struct.unpack_from("<IIQQQ", data, 8)
        if magic != HDR_MAGIC or link != base or image != len(data):
            raise RuntimeError(
                f"ddrtrain {loc}: bad header magic {magic:#x} base {link:#x} "
                f"image {image} vs file {len(data)}"
            )
        log(
            f"ddrtrain: stage {loc} @ {base:#x}: image {image} B, footprint "
            f"{mem} B (incl. {STACK} B stack) of {limit} B budget"
        )
        sizes[loc] = mem
    return sizes


def pack_payload(image: Path, out: Path) -> int:
    """LZMA-alone pack of the payload-less U-Boot (lc=3 lp=0 pb=2: what lzma_dec.c decodes)."""
    filt = [
        {
            "id": lzma.FILTER_LZMA1,
            "preset": 9 | lzma.PRESET_EXTREME,
            "lc": 3,
            "lp": 0,
            "pb": 2,
            "dict_size": 1 << 20,
        }
    ]
    raw = image.read_bytes()
    data = bytearray(lzma.compress(raw, format=lzma.FORMAT_ALONE, filters=filt))
    # lzma writes size -1; the stub reads the real size from the header
    data[5:13] = len(raw).to_bytes(8, "little")
    out.write_bytes(data)
    return len(raw)
