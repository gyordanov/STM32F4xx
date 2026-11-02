/*
  crash_log.h - backup SRAM crash record layout and end-of-job breadcrumbs.

  Shared by Src/stm32f4xx_it.c (writer), Src/my_plugin.c (reporter) and the
  DIAG-CRASH-CRUMB hunks of crash_breadcrumbs_grbl.patch / _sdcard.patch.
*/

#pragma once

#include <stdint.h>

#define CRASH_LOG_BASE  ((volatile uint32_t *)0x40024000)

// Changing the layout requires a new magic, so an older record is ignored rather than misread.
#define CRASH_MAGIC     0xDEADF002U

enum {
    CRASH_W_MAGIC = 0,
    CRASH_W_TYPE = 1,
    CRASH_W_PC = 2,
    CRASH_W_LR = 3,
    CRASH_W_UPTIME_MS = 4,
    CRASH_W_CFSR = 5,
    CRASH_W_HFSR = 6,
    CRASH_W_BFAR = 7,
    CRASH_W_RESET_CSR = 8,  // boot-time RCC->CSR, not part of the fault record
    CRASH_W_R0 = 9,
    CRASH_W_R1 = 10,
    CRASH_W_R2 = 11,
    CRASH_W_R3 = 12,
    CRASH_W_R12 = 13,
    CRASH_W_XPSR = 14,
    CRASH_W_EXC_RETURN = 15,
    CRASH_W_SP = 16,
    CRASH_W_FRAME_OK = 17,  // 0: SP was outside RAM, the frame words were not read
    CRASH_W_CRUMB = 18,     // CRASH_W_LIVE_CRUMB as it was at the fault
    CRASH_W_JOB = 19,       // CRASH_W_LIVE_JOB as it was at the fault
    CRASH_W_LIVE_CRUMB = 24,
    CRASH_W_LIVE_JOB = 25
};

typedef enum {
    CrashStep_None = 0,
    CrashStep_M2_Enter = 1,
    CrashStep_M2_SettingsRead = 2,
    CrashStep_M2_SpindleOff = 3,
    CrashStep_M2_CoolantOff = 4,
    CrashStep_M2_OnProgramCompleted = 5,
    CrashStep_M2_AtExit = 6,
    CrashStep_M2_NgcInvalidate = 7,
    CrashStep_M2_EndMessage = 8,
    CrashStep_M2_Done = 9,
    CrashStep_Fs_Completed = 10,
    CrashStep_Fs_Rewind = 11,
    CrashStep_Fs_ChainCompleted = 12,
    CrashStep_Fs_EndJob = 13,
    CrashStep_Fs_EndJobRestore = 14,
    CrashStep_Fs_EndJobFlush = 15,
    CrashStep_Fs_EndJobStreamChanged = 16,
    CrashStep_Fs_FileClose = 17,
    CrashStep_Fs_FileClosed = 18
} crash_step_t;

extern volatile uint32_t uwTick;

// One word, so a fault can never observe a torn step: the low 8 bits hold the step and
// the rest the low 24 bits of uwTick, which tell a fresh crumb from one left by an earlier job.
#define CRASH_CRUMB(step) (CRASH_LOG_BASE[CRASH_W_LIVE_CRUMB] = (uwTick << 8) | (uint32_t)(step))
#define CRASH_JOB_NOTE(flags) (CRASH_LOG_BASE[CRASH_W_LIVE_JOB] = (uint32_t)(flags))
