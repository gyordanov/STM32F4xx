#!/bin/sh
# Tests the output side of Src/usb_serial.c on the host. usage: run.sh [seeds]
# USB_SRC=<file> tests another version of the driver file.
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-.pio/host/usb_serial}
rm -rf "$OUT/inc"
mkdir -p "$OUT/inc/grbl"
for h in driver.h usb_serial.h grbl/hal.h grbl/protocol.h main.h usbd_cdc_if.h usb_device.h; do
    echo '#include "stubs.h"' > "$OUT/inc/$h"
done
# a copy, so that the quoted includes do not find the real headers next to it
cp "${USB_SRC:-Src/usb_serial.c}" "$OUT/inc/usb_serial.c"
gcc -std=gnu11 -Wall -Wextra -Wno-unused-function -g -O1 -fsanitize=address,undefined \
    -I "$OUT/inc" -I test/usb_serial test/usb_serial/test_usb.c -o "$OUT/test"
exec "$OUT/test" "$@"
