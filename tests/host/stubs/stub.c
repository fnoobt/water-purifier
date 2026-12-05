#include "esp_log.h"
#include <stddef.h>

static vprintf_like_t s_hook = NULL;

vprintf_like_t esp_log_set_vprintf(vprintf_like_t func)
{
    vprintf_like_t old = s_hook;
    s_hook = func;
    return old;
}
