#!/bin/sh
# Tests how grbl/stepper.c tells a planned stop from running dry, on the host. usage: run.sh [seeds]
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-.pio/host/motion_feed}
mkdir -p "$OUT"
for JERK in 0 1; do
    gcc -std=gnu11 -O1 -g -w -fsanitize=address -fno-sanitize-recover -I "$OUT" -I . -I grbl \
        -D N_AXIS=4 -D SEGMENT_BUFFER_SIZE=30 -D ACCELERATION_TICKS_PER_SECOND=200 -D ENABLE_JERK_ACCELERATION=$JERK \
        -D ENABLE_ACCELERATION_PROFILES=1 -D ENABLE_BACKLASH_COMPENSATION=1 \
        test/motion_feed/test_feed.c grbl/stepper.c grbl/planner.c grbl/nuts_bolts.c \
        -Wl,--unresolved-symbols=ignore-all -no-pie -o "$OUT/test" -lm
    "$OUT/test" "$@"
done
