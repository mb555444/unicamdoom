#!/bin/bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
SRC=${SRC_DIR:-$ROOT/private/upstream/doomgeneric/doomgeneric}
if [ ! -f "$SRC/Makefile" ]; then
	echo "ERROR: upstream doomgeneric sources not found at: $SRC" >&2
	echo "Clone https://github.com/ozkl/doomgeneric (commit e257a09527062bfb986b6e5e0780839b6cbd5b71) into private/upstream/doomgeneric or set SRC_DIR." >&2
	exit 1
fi
OUT=${OUT_DIR:-$ROOT/build}
WORK="$OUT/src"

CC=arm-none-eabi-gcc
OBJCOPY=arm-none-eabi-objcopy
SIZE=arm-none-eabi-size

mkdir -p "$OUT"

echo "=== Building stage2_loader.bin ==="
"$CC" -mcpu=arm7tdmi -marm -nostdlib -nostartfiles -ffreestanding \
	-Wl,-Ttext=0x007FF000 -Wl,--build-id=none \
	"$ROOT/loader/stage2_loader.s" -o "$OUT/stage2_loader.elf"
"$OBJCOPY" -O binary "$OUT/stage2_loader.elf" "$OUT/stage2_loader.bin"
ls -la "$OUT/stage2_loader.bin"

echo "=== Preparing patched doomgeneric tree ==="
rm -rf "$WORK"
mkdir -p "$WORK"
cp "$SRC"/*.c "$SRC"/*.h "$SRC/Makefile" "$WORK/"
patch -p1 -s -d "$WORK" < "$ROOT/patches/doomgeneric-unicam.patch"

echo "=== Building doom.bin (ARM7TDMI bare-metal, 0x00080000) ==="
CFLAGS=(
	-O3 -marm -mcpu=arm7tdmi -mthumb-interwork -ffunction-sections -fdata-sections
	-DNORMALUNIX -DDOOM_UNICAM -DCMAP256 -UFEATURE_SOUND
	-DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200
	-I"$WORK" -I"$ROOT/port" -include "$WORK/m_fixed.h"
)

LIST=$(sed -n 's/^SRC_DOOM = //p' "$WORK/Makefile")
fail=0

for o in $LIST; do
	case "$o" in
		doomgeneric_xlib.o|w_file_stdc.o|i_sound.o) continue ;;
	esac
	c=${o%.o}.c
	f="$WORK/$c"
	[ -f "$f" ] || { echo "missing $c" >&2; fail=1; continue; }
	"$CC" "${CFLAGS[@]}" -c "$f" -o "$OUT/$o" || { echo "FAIL $c"; fail=1; }
done

for c in doomgeneric_unicam w_file_memory syscalls log_stub mus_synth i_sound; do
	"$CC" "${CFLAGS[@]}" -c "$ROOT/port/$c.c" -o "$OUT/$c.o" || { echo "FAIL port/$c.c"; fail=1; }
done

"$CC" "${CFLAGS[@]}" -c "$ROOT/port/start.s" -o "$OUT/start.o" || { echo "FAIL port/start.s"; fail=1; }

[ "$fail" = 0 ]

"$CC" -nostartfiles -T "$ROOT/port/link.ld" "$OUT"/*.o \
	-o "$OUT/doom.elf" -Wl,--gc-sections -Wl,-Map="$OUT/doom.map" -lc -lgcc -lm

"$OBJCOPY" -O binary -R .bss "$OUT/doom.elf" "$OUT/doom.bin"
"$SIZE" "$OUT/doom.elf"
ls -lh "$OUT/doom.bin"
