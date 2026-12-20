#!/bin/sh
set -eu
cd "$(dirname "$0")"
: "${QNX_TARGET:=/opt/qnx650/target/qnx6}"
CC=arm-unknown-nto-qnx6.5.0eabi-gcc
LD=arm-unknown-nto-qnx6.5.0eabi-ld
flags="-march=armv7-a -mfloat-abi=soft -std=gnu99 -ffreestanding -fPIC -Os -fvisibility=hidden -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror -Wno-missing-field-initializers"
support=$($CC -march=armv7-a -mfloat-abi=soft -print-libgcc-file-name)
mkdir -p out
for profile in f15 f30 sport; do
    folder=out/$profile
    mkdir -p "$folder"
    if [ "$profile" = sport ]; then
        source=sport/src
        defines=""
        worker=shiftlight
    else
        source=plus/src
        defines="-DF15_QNX_GCC -DF15_HUD_PLUS_WORKER"
        [ "$profile" = f15 ] || defines="$defines -DF30_HUD_PLUS_WORKER"
        worker=hudplus
    fi
    objects=""
    for name in qnx dsi hud logic stages gate util sporthud bitmap tvhud mhud "$worker"; do
        "$CC" $flags $defines -c "$source/$name.c" -o "$folder/$name.o"
        objects="$objects $folder/$name.o"
    done
    if [ "$profile" != sport ]; then
        "$CC" $flags -Dmh_frame=deck_mh_frame -Dmh_part=deck_mh_part -Dmh_curve=deck_mh_curve -Dmh_temps=deck_mh_temps -Dmh_tyres=deck_mh_tyres -Dmh_shift=deck_mh_shift -Dmh_tyre_unit=deck_mh_tyre_unit -Dmh_fmt_pres=deck_mh_fmt_pres -c sport/src/mhud.c -o "$folder/deck-mhud.o"
        objects="$objects $folder/deck-mhud.o"
    fi
    "$LD" -shared -z max-page-size=4096 -z common-page-size=4096 --hash-style=sysv --exclude-libs ALL -soname "hud-$profile.so" -o "out/hud-$profile.so" $objects "$support" "$QNX_TARGET/armle-v7/lib/libsocket.so.3" "$QNX_TARGET/armle-v7/lib/libc.so.3"
done
