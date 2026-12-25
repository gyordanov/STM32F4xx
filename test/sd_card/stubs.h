// Just enough of the driver's headers for Src/diskio.c on the host.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#define SDCARD_ENABLE 1
#define SDCARD_SDIO 0
#define SD_CS_PIN 0
#define SD_CS_PORT 0
#define SPI_CR1_BR_0 8u
#define SPI_BAUDRATEPRESCALER_4 0x08u
#define SPI_BAUDRATEPRESCALER_16 0x18u
#define SPI_BAUDRATEPRESCALER_256 0x38u
typedef struct { void *cs_port; uint32_t cs_pin; uint32_t f_clock; } spi_slave_t;
typedef struct { uint32_t CYCCNT; } dwt_t;
extern dwt_t *DWT;
extern uint32_t SystemCoreClock;
void spi_start (spi_slave_t *d);
bool spi_select (spi_slave_t *d);
bool spi_deselect (spi_slave_t *d);
uint8_t spi_get_byte (void);
uint8_t spi_put_byte (uint8_t b);
bool spi_read (uint8_t *d, uint16_t n);
bool spi_write (uint8_t *d, uint16_t n);
enum { STATE_CYCLE = 1, STATE_HOLD = 2, STATE_SAFETY_DOOR = 4, STATE_HOMING = 8, STATE_SLEEP = 16, STATE_JOG = 32 };
typedef struct { bool abort; } system_t;
extern system_t sys;
int state_get (void);
void st_prep_buffer (void);
typedef struct { struct { bool (*get_datetime)(struct tm *); } rtc; } hal_t;
extern hal_t hal;
static inline void task_add_systick (void (*f)(void *), void *d) { (void)f; (void)d; } // masked during transfers
static inline void task_delete_systick (void (*f)(void *), void *d) { (void)f; (void)d; }
