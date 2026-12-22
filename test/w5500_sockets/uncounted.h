// The test's own memory: the counting in test_main.c is of the firmware's.
#pragma once

#include <stdlib.h>

void *__real_malloc (size_t size);
void *__real_calloc (size_t n, size_t size);
void *__real_realloc (void *p, size_t size);
void __real_free (void *p);

#define malloc __real_malloc
#define calloc __real_calloc
#define realloc __real_realloc
#define free __real_free
