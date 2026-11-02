/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * @file    stm32f4xx_it.c
  * @brief   Interrupt Service Routines.
  ******************************************************************************
  * @attention
  *
  * <h2><center>&copy; Copyright (c) 2020 STMicroelectronics.
  * All rights reserved.</center></h2>
  *
  * This software component is licensed by ST under Ultimate Liberty license
  * SLA0044, the "License"; You may not use this file except in compliance with
  * the License. You may obtain a copy of the License at:
  *                             www.st.com/SLA0044
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "main.h"
#include "stm32f4xx_it.h"
#include "driver.h"
#include "crash_log.h"
/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN TD */

/* USER CODE END TD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
 
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN PV */
__IO uint32_t cycle_count = 0;
/* USER CODE END PV */

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN PFP */

/* USER CODE END PFP */

/* Private user code ---------------------------------------------------------*/
/* USER CODE BEGIN 0 */

/* USER CODE END 0 */

/* External variables --------------------------------------------------------*/
extern PCD_HandleTypeDef hpcd_USB_OTG_FS;

/* USER CODE BEGIN EV */

/* USER CODE END EV */

/******************************************************************************/
/*           Cortex-M4 Processor Interruption and Exception Handlers          */ 
/******************************************************************************/
/**
  * @brief This function handles Non maskable interrupt.
  */
void NMI_Handler(void)
{
  /* USER CODE BEGIN NonMaskableInt_IRQn 0 */

  /* USER CODE END NonMaskableInt_IRQn 0 */
  /* USER CODE BEGIN NonMaskableInt_IRQn 1 */

  /* USER CODE END NonMaskableInt_IRQn 1 */
}

/*
 * Crash diagnostics — saves fault info to backup SRAM and reboots.
 *
 * After reboot, $I shows [LAST CRASH...] lines (see Src/my_plugin.c).
 * STM32F4 backup SRAM (4KB at 0x40024000) is battery-backed and
 * survives reset.  Layout: Inc/crash_log.h.
 */

// The faulting stack may be exhausted, so the capture never runs on it.
__attribute__((used, aligned(8))) uint32_t crash_capture_stack[64];

extern uint32_t _estack;

__attribute__((used, noreturn))
void crash_capture_and_reset (uint32_t fault_type, const uint32_t *stack, uint32_t exc_return)
{
    // Enable backup SRAM clock + power
    __HAL_RCC_PWR_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
    __HAL_RCC_BKPSRAM_CLK_ENABLE();

    volatile uint32_t *log = CRASH_LOG_BASE;
    log[CRASH_W_MAGIC] = 0; // a capture cut short must not validate old words under the new fault

    // Dereferencing an SP outside RAM would fault again and lock up with no record.
    uint32_t sp = (uint32_t)stack;
    bool frame_ok = !(sp & 3U) && sp >= SRAM1_BASE && sp <= (uint32_t)&_estack - 32U;

    log[CRASH_W_R0]  = frame_ok ? stack[0] : 0;
    log[CRASH_W_R1]  = frame_ok ? stack[1] : 0;
    log[CRASH_W_R2]  = frame_ok ? stack[2] : 0;
    log[CRASH_W_R3]  = frame_ok ? stack[3] : 0;
    log[CRASH_W_R12] = frame_ok ? stack[4] : 0;
    log[CRASH_W_LR]  = frame_ok ? stack[5] : 0;
    log[CRASH_W_PC]  = frame_ok ? stack[6] : 0;
    log[CRASH_W_XPSR] = frame_ok ? stack[7] : 0;
    log[CRASH_W_FRAME_OK] = frame_ok;
    log[CRASH_W_SP] = sp;
    log[CRASH_W_EXC_RETURN] = exc_return;
    log[CRASH_W_TYPE] = fault_type;
    log[CRASH_W_UPTIME_MS] = uwTick;
    log[CRASH_W_CFSR] = SCB->CFSR;
    log[CRASH_W_HFSR] = SCB->HFSR;
    log[CRASH_W_BFAR] = SCB->BFAR;
    log[CRASH_W_CRUMB] = log[CRASH_W_LIVE_CRUMB];
    log[CRASH_W_JOB] = log[CRASH_W_LIVE_JOB];

    __DSB();
    log[CRASH_W_MAGIC] = CRASH_MAGIC;
    __DSB();

    NVIC_SystemReset();
}

// The stacked frame on Cortex-M4 exception entry is:
// SP+0: R0, SP+4: R1, SP+8: R2, SP+12: R3,
// SP+16: R12, SP+20: LR, SP+24: PC, SP+28: xPSR
// EXC_RETURN bit 2 says which stack holds it (MSP or PSP). Naked, because any compiler
// prologue would move SP and clobber LR before they are read.

#define FAULT_HANDLER(name, type_id)                            \
__attribute__((naked)) void name(void) {                        \
    __asm volatile (                                            \
        "MOV   R2, LR     \n"                                  \
        "TST   LR, #4     \n"                                  \
        "ITE   EQ         \n"                                  \
        "MRSEQ R1, MSP    \n"                                  \
        "MRSNE R1, PSP    \n"                                  \
        "MOVS  R0, %[type] \n"                                 \
        "MOVW  R3, #:lower16:crash_capture_stack+256 \n"       \
        "MOVT  R3, #:upper16:crash_capture_stack+256 \n"       \
        "MSR   MSP, R3    \n"                                  \
        "B     crash_capture_and_reset \n"                     \
        : : [type] "I" (type_id)                                \
    );                                                          \
}

FAULT_HANDLER(HardFault_Handler,  1)
FAULT_HANDLER(MemManage_Handler,  2)
FAULT_HANDLER(BusFault_Handler,   3)
FAULT_HANDLER(UsageFault_Handler, 4)

/**
  * @brief This function handles System service call via SWI instruction.
  */
void SVC_Handler(void)
{
  /* USER CODE BEGIN SVCall_IRQn 0 */

  /* USER CODE END SVCall_IRQn 0 */
  /* USER CODE BEGIN SVCall_IRQn 1 */

  /* USER CODE END SVCall_IRQn 1 */
}

/**
  * @brief This function handles Debug monitor.
  */
void DebugMon_Handler(void)
{
  /* USER CODE BEGIN DebugMonitor_IRQn 0 */

  /* USER CODE END DebugMonitor_IRQn 0 */
  /* USER CODE BEGIN DebugMonitor_IRQn 1 */

  /* USER CODE END DebugMonitor_IRQn 1 */
}

/**
  * @brief This function handles Pendable request for system service.
  */
void PendSV_Handler(void)
{
  /* USER CODE BEGIN PendSV_IRQn 0 */

  /* USER CODE END PendSV_IRQn 0 */
  /* USER CODE BEGIN PendSV_IRQn 1 */

  /* USER CODE END PendSV_IRQn 1 */
}

/**
  * @brief This function handles System tick timer.
  */
void SysTick_Handler(void)
{
  /* USER CODE BEGIN SysTick_IRQn 0 */
  cycle_count = DWT->CYCCNT;
  /* USER CODE END SysTick_IRQn 0 */
  HAL_IncTick();
  /* USER CODE BEGIN SysTick_IRQn 1 */
  Driver_IncTick();
  /* USER CODE END SysTick_IRQn 1 */
}

/******************************************************************************/
/* STM32F4xx Peripheral Interrupt Handlers                                    */
/* Add here the Interrupt Handlers for the used peripherals.                  */
/* For the available peripheral interrupt handler names,                      */
/* please refer to the startup file (startup_stm32f4xx.s).                    */
/******************************************************************************/

/**
  * @brief This function handles USB On The Go FS global interrupt.
  */
#if USB_SERIAL_CDC
void OTG_FS_IRQHandler(void)
{
  /* USER CODE BEGIN OTG_FS_IRQn 0 */

  /* USER CODE END OTG_FS_IRQn 0 */
  HAL_PCD_IRQHandler(&hpcd_USB_OTG_FS);
  /* USER CODE BEGIN OTG_FS_IRQn 1 */

  /* USER CODE END OTG_FS_IRQn 1 */
}
#endif
/* USER CODE BEGIN 1 */

/* USER CODE END 1 */
/************************ (C) COPYRIGHT STMicroelectronics *****END OF FILE****/
