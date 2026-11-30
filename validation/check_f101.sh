#!/bin/sh
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cc=${CLANG:-clang}
ld=${LLD:-ld.lld}
flags="--target=riscv32-unknown-elf -march=rv32imac_zicsr_zifencei -mabi=ilp32 -std=gnu11 -Os -ffreestanding -Wall -Wextra -Werror"
"$cc" $flags -I"$root/validation/sdk_stub" -I"$root/bare-mmap" -c "$root/bare-mmap/mmap_driver_aw_f101.c" -o "$work/f101.o"
"$cc" $flags -I"$root/bare-mmap" -c "$root/bare-mmap/baremmap.c" -o "$work/core.o"
"$ld" -r "$work/f101.o" "$work/core.o" -o "$work/combined.o"
nm -u "$work/combined.o"
if nm -u "$work/combined.o" | grep -E ' (driver_[[:alnum:]_]+|page_fault|dma_done)$'; then exit 1; fi
printf '%s\n' 'RV32 declaration-fixture compile and partial link: PASS'
