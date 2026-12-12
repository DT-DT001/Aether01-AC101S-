#pragma once

#include "driver/i2c_master.h"
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DPS368_I2C_ADDRESS 0x77

typedef struct dps368_dev_t *dps368_handle_t;

typedef struct {
    float pressure_pa;
    float temperature_c;
    uint8_t product_id;
    bool extended_compensation;
} dps368_sample_t;

esp_err_t dps368_new(i2c_master_bus_handle_t bus, dps368_handle_t *out_handle);
esp_err_t dps368_del(dps368_handle_t handle);
esp_err_t dps368_read(dps368_handle_t handle, dps368_sample_t *sample);
/** Sole-owner API: stop the sampler first. Enter standby with readback,
 * preserving the temperature source. False restores the previous mode. */
esp_err_t dps368_set_sleep(dps368_handle_t handle, bool sleep);

#ifdef __cplusplus
}
#endif
