// The NVS store of the parameter registry (tune_params.h), for tp_init() on the board; nvs_flash_init() comes first.
#pragma once

#include "tune_params.h"

const tp_store_t *tune_params_nvs_store(void);
