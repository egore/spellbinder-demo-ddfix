#!/bin/sh
# Build ddfix and produce a patched game.dll.
#   ./build.sh [original game.dll] [output]
set -e
cd "$(dirname "$0")"
ORIG=${1:-../game.dll.orig}
[ -f "$ORIG" ] || ORIG=../game.dll
OUT=${2:-game_patched.dll}

# sha256 of the unmodified 1999 game.dll (0.70 demo)
EXPECTED_SHA256=82ff8632b09f7a7f86c6904f6ba5fb63161e9939472974620e142558052738c0
ACTUAL_SHA256=$(sha256sum "$ORIG" | awk '{print $1}')
if [ "$ACTUAL_SHA256" != "$EXPECTED_SHA256" ]; then
    echo "error: $ORIG is not the original game.dll" >&2
    echo "  expected sha256 $EXPECTED_SHA256" >&2
    echo "  actual   sha256 $ACTUAL_SHA256" >&2
    echo "  (already patched? pass the pristine file, e.g. ../game.dll.orig or ../game2.dll)" >&2
    exit 1
fi

clang -target i386-pc-none-elf -m32 -ffreestanding -fno-builtin -fno-pic -fno-pie \
      -fno-stack-protector -fno-asynchronous-unwind-tables -mno-sse -mno-mmx -O2 -Wall \
      -c ddfix.c -o ddfix.o
ld.lld -m elf_i386 -T ddfix.ld --oformat=binary -o ddfix.bin ddfix.o
ld.lld -m elf_i386 -T ddfix.ld -o ddfix.elf ddfix.o
BASE=0x87c000
END=$(nm ddfix.elf | awk '/ddfix_end/{print "0x"$1}')
ENTRY=$(nm ddfix.elf | awk '/ ddfix_entry$/{print "0x"$1}')
python3 patch_pe.py "$ORIG" ddfix.bin "$OUT" $((END - BASE)) "$ENTRY"
