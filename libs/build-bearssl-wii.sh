#!/bin/bash
# Builds BearSSL for the Wii: libs/bearssl/build-wii/libbearssl.a
#
# Run inside the devkitpro/devkitppc container, from /work/libs:
#   MSYS_NO_PATHCONV=1 docker run --rm -v "/path/to/srb2kart-wii:/work" -w /work/libs \
#       devkitpro/devkitppc:latest bash build-bearssl-wii.sh
#
# The source in libs/bearssl is BearSSL's git head 7bea48e (2026-04-06), from
# https://www.bearssl.org/git/BearSSL, with T0Comp.exe taken out. Not the 0.6
# release: i_wiihttp.c needs the date callback that came after it.
#
# BearSSL's own Makefile is not used: all of src/ is compiled as it is.

set -e

DEVKITPPC=${DEVKITPPC:-/opt/devkitpro/devkitPPC}
CC=$DEVKITPPC/bin/powerpc-eabi-gcc
AR=$DEVKITPPC/bin/powerpc-eabi-ar

SRC=bearssl
OUT=$SRC/build-wii
OBJ=$OUT/obj

MACHINE="-mrvl -mcpu=750 -meabi -mhard-float -DGEKKO"

# Nothing is left to BearSSL's guessing:
#  - no source of random numbers and no clock of its own (i_wiihttp.c gives both)
#  - 32-bit code only
#  - no reading of words through pointers that may not be aligned. BearSSL would
#    turn BR_BE_UNALIGNED on for any big-endian PowerPC. A compiler is then free
#    to move a 64-bit value through a floating point register, and the 750 traps
#    on that when the address is not a multiple of four. This compiler was not
#    seen doing it; with the setting off it cannot come to matter.
BRCONF="-DBR_USE_URANDOM=0 -DBR_USE_GETENTROPY=0 -DBR_USE_WIN32_RAND=0 -DBR_RDRAND=0 \
-DBR_USE_UNIX_TIME=0 -DBR_USE_WIN32_TIME=0 \
-DBR_64=0 -DBR_INT128=0 -DBR_UMUL128=0 \
-DBR_LE_UNALIGNED=0 -DBR_BE_UNALIGNED=0 \
-DBR_POWER8=0 -DBR_AES_X86NI=0 -DBR_SSE2=0"

CFLAGS="-O2 $MACHINE -ffunction-sections -fdata-sections -W -Wall $BRCONF -I$SRC/inc -I$SRC/src"

rm -rf "$OUT"
mkdir -p "$OBJ"

export CC CFLAGS OBJ

# file names are unique over all of src/ (BearSSL's Makefile leans on that too)
find $SRC/src -name '*.c' | sort | xargs -P "$(nproc)" -I{} sh -c '
	o=$OBJ/$(basename "$1" .c).o
	$CC $CFLAGS -c -o "$o" "$1" || exit 255
' sh {}

count=$(find $OBJ -name '*.o' | wc -l)
want=$(find $SRC/src -name '*.c' | wc -l)
if [ "$count" != "$want" ]; then
	echo "only $count of $want files compiled" >&2
	exit 1
fi

rm -f $OUT/libbearssl.a
$AR rcs $OUT/libbearssl.a $(find $OBJ -name '*.o' | sort)

# the objects are not needed once they are in the library
rm -rf "$OBJ"

ls -l $OUT/libbearssl.a
