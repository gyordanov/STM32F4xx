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
#include "driver.h"
#include "main.h"
#include "crash_log.h"
#include "sd_stats.h"

#if defined(__has_include)
#if __has_include("flexi_version.h")
#include "flexi_version.h" // Written by flexi_version.py
#endif
#endif

// From spi.c — SPI timeout diagnostic counter
extern volatile uint32_t spi_timeout_count;
// From sysmem.c
extern void sysmem_usage (uint32_t *heap, uint32_t *stack, uint32_t *gap);

static const char *fault_names[] = { "?", "HardFault", "MemManage", "BusFault", "UsageFault" };

static const char *crash_step_names[] = {
    [CrashStep_None] = "none",
    [CrashStep_M2_Enter] = "m2_enter",
    [CrashStep_M2_SettingsRead] = "m2_settings",
    [CrashStep_M2_SpindleOff] = "m2_spindle_off",
    [CrashStep_M2_CoolantOff] = "m2_coolant_off",
    [CrashStep_M2_OnProgramCompleted] = "m2_on_completed",
    [CrashStep_M2_AtExit] = "m2_at_exit",
    [CrashStep_M2_NgcInvalidate] = "m2_ngc_invalidate",
    [CrashStep_M2_EndMessage] = "m2_end_msg",
    [CrashStep_M2_Done] = "m2_done",
    [CrashStep_Fs_Completed] = "fs_completed",
    [CrashStep_Fs_Rewind] = "fs_rewind",
    [CrashStep_Fs_ChainCompleted] = "fs_chain",
    [CrashStep_Fs_EndJob] = "fs_end_job",
    [CrashStep_Fs_EndJobRestore] = "fs_restore",
    [CrashStep_Fs_EndJobFlush] = "fs_flush",
    [CrashStep_Fs_EndJobStreamChanged] = "fs_stream_changed",
    [CrashStep_Fs_FileClose] = "fs_file_close",
    [CrashStep_Fs_FileClosed] = "fs_file_closed"
};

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
        log[CRASH_W_MAGIC] = 0;
        hal.stream.write("[CRASH LOG CLEARED]" ASCII_EOL);
        return Status_OK;
    }

    return on_unknown_sys_command ? on_unknown_sys_command(state, line) : Status_Unhandled;
}

// Inject M0 when an SD/file stream starts (non-file -> file transition).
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
        char m0[5];
        strcpy(m0, "M0");
        gc_execute_block(m0);
    } else
        was_file = is_file;
}

static void report_options (bool newopt)
{
    on_report_options(newopt);

    if(!newopt) {
        report_plugin("SD Pause", "0.02");
#ifdef FLEXI_VERSION
        hal.stream.write("[BUILD:" FLEXI_VERSION "]" ASCII_EOL);
#endif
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

        uint32_t heap, stack, gap;
        sysmem_usage(&heap, &stack, &gap);
        hal.stream.write("[MEM:heap=");
        hal.stream.write(uitoa(heap));
        hal.stream.write(" stack=");
        hal.stream.write(uitoa(stack));
        hal.stream.write(" gap=");
        hal.stream.write(uitoa(gap));
        hal.stream.write("]" ASCII_EOL);

        hal.stream.write("[MOTION FEED:longest gap=");
        hal.stream.write(uitoa(st_feed_stats.max_gap_ms));
        hal.stream.write("ms of ");
        hal.stream.write(uitoa(SEGMENT_BUFFER_SIZE * 1000 / ACCELERATION_TICKS_PER_SECOND));
        hal.stream.write(" ran dry=");
        hal.stream.write(uitoa(st_feed_stats.starved));
        hal.stream.write("]" ASCII_EOL);

#if SDCARD_ENABLE && !SDCARD_SDIO
        if(sd_stats.prescaler) {
            hal.stream.write("[SD CARD:");
            hal.stream.write(uitoa(HAL_RCC_GetPCLK2Freq() / sd_stats.prescaler / 1000));
            hal.stream.write("kHz checked=");
            hal.stream.write(sd_stats.crc ? "yes" : "no");
            hal.stream.write(" errors=");
            hal.stream.write(uitoa(sd_stats.errors));
            hal.stream.write(" slowest read=");
            hal.stream.write(uitoa((sd_stats.read_us + 999) / 1000));
            hal.stream.write("ms busy=");
            hal.stream.write(uitoa((sd_stats.busy_us + 999) / 1000));
            hal.stream.write("ms]" ASCII_EOL);
        }
#endif

        // Report last reset cause + last crash from backup SRAM
        volatile uint32_t *log = CRASH_LOG_BASE;
        report_reset_cause(log[CRASH_W_RESET_CSR]);

        if(log[CRASH_W_MAGIC] == CRASH_MAGIC) {
            uint32_t fault = log[CRASH_W_TYPE];
            const char *name = fault >= 1 && fault <= 4 ? fault_names[fault] : fault_names[0];
            uint32_t crash_sec = log[CRASH_W_UPTIME_MS] / 1000;

            hal.stream.write("[LAST CRASH:");
            hal.stream.write(name);
            hal.stream.write(" PC:0x");
            hal.stream.write(u32hex(log[CRASH_W_PC]));
            hal.stream.write(" LR:0x");
            hal.stream.write(u32hex(log[CRASH_W_LR]));
            hal.stream.write(" CFSR:0x");
            hal.stream.write(u32hex(log[CRASH_W_CFSR]));
            hal.stream.write(" HFSR:0x");
            hal.stream.write(u32hex(log[CRASH_W_HFSR]));
            hal.stream.write(" BFAR:0x");
            hal.stream.write(u32hex(log[CRASH_W_BFAR]));
            hal.stream.write(" after ");
            hal.stream.write(uitoa(crash_sec));
            hal.stream.write("s]" ASCII_EOL);

            hal.stream.write("[LAST CRASH REGS:R0:0x");
            hal.stream.write(u32hex(log[CRASH_W_R0]));
            hal.stream.write(" R1:0x");
            hal.stream.write(u32hex(log[CRASH_W_R1]));
            hal.stream.write(" R2:0x");
            hal.stream.write(u32hex(log[CRASH_W_R2]));
            hal.stream.write(" R3:0x");
            hal.stream.write(u32hex(log[CRASH_W_R3]));
            hal.stream.write(" R12:0x");
            hal.stream.write(u32hex(log[CRASH_W_R12]));
            hal.stream.write(" xPSR:0x");
            hal.stream.write(u32hex(log[CRASH_W_XPSR]));
            hal.stream.write("]" ASCII_EOL);

            uint32_t crumb = log[CRASH_W_CRUMB];
            uint32_t step = crumb & 0xFFU;
            // Both ticks are shifted up so the 24-bit crumb tick subtracts correctly across its wrap.
            uint32_t step_age_ms = ((log[CRASH_W_UPTIME_MS] << 8) - (crumb & ~0xFFU)) >> 8;

            hal.stream.write("[LAST CRASH CTX:EXC:0x");
            hal.stream.write(u32hex(log[CRASH_W_EXC_RETURN]));
            hal.stream.write(" SP:0x");
            hal.stream.write(u32hex(log[CRASH_W_SP]));
            hal.stream.write(log[CRASH_W_FRAME_OK] ? " FRAME:ok" : " FRAME:bad_sp");
            hal.stream.write(" STEP:");
            hal.stream.write(uitoa(step));
            hal.stream.write(":");
            hal.stream.write(step < sizeof(crash_step_names) / sizeof(crash_step_names[0]) ? crash_step_names[step] : "?");
            hal.stream.write(" AGE:");
            hal.stream.write(step == CrashStep_None ? "-" : uitoa(step_age_ms));
            hal.stream.write("ms JOB:0x");
            hal.stream.write(u32hex(log[CRASH_W_JOB]));
            hal.stream.write("]" ASCII_EOL);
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
    log[CRASH_W_RESET_CSR] = RCC->CSR;
    // Crumbs from the previous boot would carry a meaningless tick into the next crash record.
    log[CRASH_W_LIVE_CRUMB] = 0;
    log[CRASH_W_LIVE_JOB] = 0;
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
