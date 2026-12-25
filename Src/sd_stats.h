/* How the SD card behaves since it was mounted, for $I. Filled in by diskio.c. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t prescaler; // SPI clock divider in use, 0: no card mounted yet
    uint32_t errors;    // failed transfers, each one also lowers the clock one step
    uint32_t read_us;   // longest wait for data after a read command
    uint32_t busy_us;   // longest time the card was busy, mostly after a write
    bool crc;           // transfers are checked
} sd_stats_t;

extern sd_stats_t sd_stats;
