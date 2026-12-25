#!/bin/sh
# Tests how moves with limited jerk come to a stop, on the host. usage: run.sh [scan | trace <mm> <feed> | gcode <file>]
# STEPPER=<file> PLANNER=<file> test other versions of the two files.
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-.pio/host/jerk_stop}
mkdir -p "$OUT"
gcc -std=gnu11 -O2 -g -w -I "$OUT" -I . -I grbl \
    -D N_AXIS=4 -D SEGMENT_BUFFER_SIZE=30 -D ACCELERATION_TICKS_PER_SECOND=200 -D ENABLE_JERK_ACCELERATION=1 \
    -D ENABLE_ACCELERATION_PROFILES=1 -D ENABLE_BACKLASH_COMPENSATION=1 \
    test/jerk_stop/test_stop.c "${STEPPER:-grbl/stepper.c}" "${PLANNER:-grbl/planner.c}" grbl/nuts_bolts.c \
    -Wl,--unresolved-symbols=ignore-all -no-pie -o "$OUT/test" -lm
exec "$OUT/test" "$@"
