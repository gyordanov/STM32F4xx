/*
  my_plugin.c - plugin for pausing (enter feed hold) when a SD file is run.
  
  A cycle start command has to be issued to start execution.

  Part of grblHAL

  Public domain.
  This code is is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
*/

#include "grbl/hal.h"
#include "grbl/gcode.h"
#include "main.h"

// From spi.c — SPI timeout diagnostic counter
extern volatile uint32_t spi_timeout_count;

// Crash log in backup SRAM (written by fault handlers in stm32f4xx_it.c)
#define CRASH_LOG_BASE  ((volatile uint32_t *)0x40024000)
#define CRASH_MAGIC     0xDEAD0FAU
// Layout: [0]=magic [1]=fault_type [2]=PC [3]=LR [4]=uptime_ms
//         [5]=CFSR [6]=HFSR [7]=BFAR [8]=last RCC->CSR snapshot

#define RESET_CSR_OFFSET 8

static const char *fault_names[] = { "?", "HardFault", "MemManage", "BusFault", "UsageFault" };

static char *u32hex (uint32_t v)
{
    static char buf[9];
    static const char hex[] = "0123456789ABCDEF";
    for (int i = 7; i >= 0; i--) {
        buf[i] = hex[v & 0xF];
        v >>= 4;
    }
    buf[8] = '\0';
    return buf;
}

static void report_reset_cause (uint32_t csr)
{
    hal.stream.write("[LAST RESET:");
    bool any = false;
    if(csr & RCC_CSR_LPWRRSTF) { hal.stream.write("LPWR ");  any = true; }
    if(csr & RCC_CSR_WWDGRSTF) { hal.stream.write("WWDG ");  any = true; }
    if(csr & RCC_CSR_IWDGRSTF) { hal.stream.write("IWDG ");  any = true; }
    if(csr & RCC_CSR_SFTRSTF)  { hal.stream.write("SFT ");   any = true; }
    if(csr & RCC_CSR_PORRSTF)  { hal.stream.write("POR ");   any = true; }
    if(csr & RCC_CSR_PINRSTF)  { hal.stream.write("PIN ");   any = true; }
    if(csr & RCC_CSR_BORRSTF)  { hal.stream.write("BOR ");   any = true; }
    if(!any) hal.stream.write("none ");
    hal.stream.write("CSR:0x");
    hal.stream.write(u32hex(csr));
    hal.stream.write("]" ASCII_EOL);
}

static on_stream_changed_ptr on_stream_changed;
static on_report_options_ptr on_report_options;
static on_unknown_sys_command_ptr on_unknown_sys_command;

static status_code_t crashclr_command (sys_state_t state, char *line)
{
    if(!strcmp(line, "CRASHCLR")) {
        volatile uint32_t *log = CRASH_LOG_BASE;
        __HAL_RCC_PWR_CLK_ENABLE();
        HAL_PWR_EnableBkUpAccess();
        __HAL_RCC_BKPSRAM_CLK_ENABLE();
        log[0] = 0;
        hal.stream.write("[CRASH LOG CLEARED]" ASCII_EOL);
        return Status_OK;
    }

    return on_unknown_sys_command ? on_unknown_sys_command(state, line) : Status_Unhandled;
}

// Inject M1 when an SD/file stream starts (non-file -> file transition).
// The sdcard plugin re-binds a running job to a reconnected sender and then
// signals a stream change with the file still active; tracking the previous
// state keeps that from pausing a running job (the pre-refactor core passed
// the new, non-file stream type in that case).
static void stream_changed (void)
{
    static bool was_file = false;
    bool is_file;

    if(on_stream_changed)
        on_stream_changed();

    is_file = stream_is_file();

    if(is_file && !was_file) {
        was_file = true;
        char m1[5];
        strcpy(m1, "M1");
        gc_execute_block(m1);
    } else
        was_file = is_file;
}

static void report_options (bool newopt)
{
    on_report_options(newopt);

    if(!newopt) {
        report_plugin("SD Pause", "0.02");
        hal.stream.write("[SPI TIMEOUTS:");
        hal.stream.write(uitoa(spi_timeout_count));
        hal.stream.write("]" ASCII_EOL);

        uint32_t sec = hal.get_elapsed_ticks() / 1000;
        uint32_t h = sec / 3600;
        uint32_t m = (sec % 3600) / 60;
        uint32_t s = sec % 60;
        hal.stream.write("[UPTIME:");
        hal.stream.write(uitoa(h));
        hal.stream.write("h ");
        hal.stream.write(uitoa(m));
        hal.stream.write("m ");
        hal.stream.write(uitoa(s));
        hal.stream.write("s]" ASCII_EOL);

        // Report last reset cause + last crash from backup SRAM
        volatile uint32_t *log = CRASH_LOG_BASE;
        report_reset_cause(log[RESET_CSR_OFFSET]);

        if(log[0] == CRASH_MAGIC) {
            uint32_t fault = log[1];
            const char *name = fault >= 1 && fault <= 4 ? fault_names[fault] : fault_names[0];
            uint32_t crash_sec = log[4] / 1000;

            hal.stream.write("[LAST CRASH:");
            hal.stream.write(name);
            hal.stream.write(" PC:0x");
            hal.stream.write(u32hex(log[2]));
            hal.stream.write(" LR:0x");
            hal.stream.write(u32hex(log[3]));
            hal.stream.write(" CFSR:0x");
            hal.stream.write(u32hex(log[5]));
            hal.stream.write(" HFSR:0x");
            hal.stream.write(u32hex(log[6]));
            hal.stream.write(" BFAR:0x");
            hal.stream.write(u32hex(log[7]));
            hal.stream.write(" after ");
            hal.stream.write(uitoa(crash_sec));
            hal.stream.write("s]" ASCII_EOL);
            // Persists until cleared with $CRASHCLR
        }
    }
}

void my_plugin_init (void)
{
    // Capture reset cause from RCC->CSR before anything clears it.
    // Save to backup SRAM so $I can show why the last reset happened
    // even after we clear the hardware flags.
    __HAL_RCC_PWR_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
    __HAL_RCC_BKPSRAM_CLK_ENABLE();

    volatile uint32_t *log = CRASH_LOG_BASE;
    log[RESET_CSR_OFFSET] = RCC->CSR;
    __DSB();
    __HAL_RCC_CLEAR_RESET_FLAGS();

    on_stream_changed = grbl.on_stream_changed;
    grbl.on_stream_changed = stream_changed;

    on_report_options = grbl.on_report_options;
    grbl.on_report_options = report_options;

    on_unknown_sys_command = grbl.on_unknown_sys_command;
    grbl.on_unknown_sys_command = crashclr_command;

#if KEEPOUT_ENABLE
    extern void keepout_init (void);
    keepout_init();
#endif
}
