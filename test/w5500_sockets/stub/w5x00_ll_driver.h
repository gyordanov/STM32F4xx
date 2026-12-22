#pragma once

#include "wizchip_conf.h"

typedef enum { WizChipInit_OK = 0, WizChipInit_WrongChip = -2 } wizchip_init_err_t;

void wizchip_reset (void);
wizchip_init_err_t wizchip_initialize (void);
