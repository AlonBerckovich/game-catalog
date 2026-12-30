#pragma once
#include <assert.h>
// Non-recursive like the real mutex: taking it twice is a deadlock on the board.
typedef int *SemaphoreHandle_t;
#define portMAX_DELAY 0
#define xSemaphoreTake(m, t) do { assert(*(m) == 0); *(m) = 1; } while (0)
#define xSemaphoreGive(m) do { assert(*(m) == 1); *(m) = 0; } while (0)
