#pragma once

#include <stdlib.h>
#include "esp_heap_caps.h"

/* Forced include for ESP-IDF task_wdt.c. Retain free() compatibility. */
#define calloc(count, size) heap_caps_calloc((count), (size), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
