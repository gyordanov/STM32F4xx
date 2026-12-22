#!/bin/sh
# Tests Src/keepout_home.h on the host. usage: run.sh
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-.pio/host/keepout_home}
mkdir -p "$OUT"
gcc -std=gnu11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I Src test/keepout_home/test_home.c -o "$OUT/test" -lm
exec "$OUT/test"
