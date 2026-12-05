#pragma once
#include "freertos/FreeRTOS.h"
#define taskENTER_CRITICAL(mux) ((void)(mux))
#define taskEXIT_CRITICAL(mux) ((void)(mux))
