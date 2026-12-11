#pragma once

#include <stdlib.h>
#include "esp_heap_caps.h"

/* Only the pthread key/value lists, including entries used by the scheduler. */
#define malloc(size) heap_caps_malloc((size), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define calloc(count, size) heap_caps_calloc((count), (size), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
