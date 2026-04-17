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
 * After reboot, $I shows [CRASH:type PC:xxxxxxxx LR:xxxxxxxx UPTIME:Ns]
 * so we know what happened and where.
 *
 * STM32F4 backup SRAM (4KB at 0x40024000) is battery-backed and
 * survives reset.  We use the first 32 bytes as a crash log.
 */
#define CRASH_LOG_BASE  ((volatile uint32_t *)0x40024000)
#define CRASH_MAGIC     0xDEAD0FAU
// Layout: [0]=magic [1]=fault_type [2]=PC [3]=LR [4]=uptime_ms
//         [5]=CFSR [6]=HFSR [7]=BFAR

__attribute__((used))
static void save_crash_and_reset (uint32_t fault_type, uint32_t *stack)
{
    // Enable backup SRAM clock + power
    __HAL_RCC_PWR_CLK_ENABLE();
    HAL_PWR_EnableBkUpAccess();
    __HAL_RCC_BKPSRAM_CLK_ENABLE();

    volatile uint32_t *log = CRASH_LOG_BASE;
    log[0] = CRASH_MAGIC;
    log[1] = fault_type;
    log[2] = stack[6];  // PC (return address from stacked frame)
    log[3] = stack[5];  // LR (link register)
    log[4] = uwTick;    // uptime in ms
    log[5] = SCB->CFSR; // Configurable Fault Status Register
    log[6] = SCB->HFSR; // Hard Fault Status Register
    log[7] = SCB->BFAR; // Bus Fault Address Register

    __DSB();

    NVIC_SystemReset();
}

// The stacked frame on Cortex-M4 exception entry is:
// SP+0: R0, SP+4: R1, SP+8: R2, SP+12: R3,
// SP+16: R12, SP+20: LR, SP+24: PC, SP+28: xPSR
// We need to figure out which stack pointer was active (MSP or PSP).

#define FAULT_HANDLER(name, type_id)                            \
void name(void) {                                               \
    uint32_t *sp;                                               \
    __asm volatile (                                            \
        "TST   LR, #4     \n"                                  \
        "ITE   EQ         \n"                                  \
        "MRSEQ %0, MSP    \n"                                  \
        "MRSNE %0, PSP    \n"                                  \
        : "=r" (sp)                                             \
    );                                                          \
    save_crash_and_reset(type_id, sp);                          \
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
