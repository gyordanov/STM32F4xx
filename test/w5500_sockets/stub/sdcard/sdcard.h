#pragma once

#include "grbl/vfs.h"

struct fatfs;
struct fatfs *sdcard_getfs (void);
