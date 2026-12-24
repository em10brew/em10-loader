#!/bin/sh
# isacheck.sh FILE.elf — fail if FILE holds an instruction the camera's
# MN103S core lacks: anything that disassembles differently as plain MN10300
# than as AM33-2 (extended registers, post-increment, LIW pairs, FPU).
# em10emu models AM33-2 and would run those without complaint.
# TOOLCHAIN is the tool prefix (default mn10300-elf-, from PATH).
set -eu
od="${TOOLCHAIN:-mn10300-elf-}objdump"
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT
"$od" -d -m mn10300 "$1" > "$t/mn10300"
"$od" -d -m am33-2 "$1" > "$t/am33"
# the first 3 lines name the file and format
sed 1,3d "$t/mn10300" > "$t/a"
sed 1,3d "$t/am33" > "$t/b"
[ -s "$t/a" ] || { echo "$1: nothing to disassemble" >&2; exit 1; }
diff "$t/a" "$t/b" > "$t/d" && exit 0
echo "$1: AM33-only instructions:" >&2
grep '^>' "$t/d" | head -20 >&2
exit 1
