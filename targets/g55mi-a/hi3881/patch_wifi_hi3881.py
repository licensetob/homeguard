#!/usr/bin/env python3
"""Patch upstream themactep/wifi-hi3881 for Linux ARM (Goke GK7205V300 / Hi3516EV300)."""

from __future__ import annotations

import argparse
from pathlib import Path


def patch_tree(repo_dir: Path) -> None:
    sdio_host = repo_dir / "driver" / "oal" / "oal_sdio_host.c"
    raw = sdio_host.read_bytes()

    for inc in (b"#include <mach/jzmmc.h>\n", b"#include <mach/jzmmc.h>\r\n",
                b"#include <soc/gpio.h>\n", b"#include <soc/gpio.h>\r\n"):
        raw = raw.replace(inc, b"")

    raw = raw.replace(b"    jzmmc_manual_detect(1, 1);", b"    hi_unref_param(val);")
    sdio_host.write_bytes(raw)

    top_makefile = repo_dir / "Makefile"
    if top_makefile.is_file():
        mraw = top_makefile.read_bytes()
        mraw = mraw.replace(b"make ARCH=mips ", b"make ARCH=$(ARCH) ")
        top_makefile.write_bytes(mraw)


def main() -> int:
    parser = argparse.ArgumentParser(description="Patch wifi-hi3881 for GK7205V300")
    parser.add_argument("repo_dir", type=Path, help="Path to wifi-hi3881 checkout")
    args = parser.parse_args()
    patch_tree(args.repo_dir.resolve())
    print(f"Patched wifi-hi3881 in {args.repo_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
