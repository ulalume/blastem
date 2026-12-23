#!/bin/sh
# Rebuild the test ROMs from rom.s (needs m68k-elf-as/ld; the .bin files are committed).
set -e
cd "$(dirname "$0")"
n=0
for name in pass fail hang screen bench freeze blank divu odd halt; do
	m68k-elf-as --register-prefix-optional -m68000 --defsym MODE=$n -o /tmp/kit-rom-$n.o rom.s
	m68k-elf-ld -e 0 -Ttext 0 --oformat binary -o $name.bin /tmp/kit-rom-$n.o
	rm -f /tmp/kit-rom-$n.o
	n=$((n + 1))
done
