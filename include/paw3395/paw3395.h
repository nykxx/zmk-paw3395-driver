// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define PAW3395_CPI_MIN 50
#define PAW3395_CPI_MAX 26000
#define PAW3395_CPI_STEP 50

static inline bool paw3395_cpi_valid(uint16_t cpi) {
    return cpi >= PAW3395_CPI_MIN && cpi <= PAW3395_CPI_MAX && cpi % PAW3395_CPI_STEP == 0;
}

#ifdef __cplusplus
extern "C" {
#endif

/* CPIの変更をモーションスレッドに依頼する。CPIが無効なら-EINVALを返す。 */
int paw3395_set_cpi(uint16_t cpi);

#ifdef __cplusplus
}
#endif
