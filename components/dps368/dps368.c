#include "dps368.h"

#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"

#define DPS368_REG_PSR_B2    0x00
#define DPS368_REG_PRS_CFG   0x06
#define DPS368_REG_TMP_CFG   0x07
#define DPS368_REG_MEAS_CFG  0x08
#define DPS368_REG_CFG       0x09
#define DPS368_REG_PRODUCT  0x0D
#define DPS368_REG_COEF      0x10
#define DPS368_REG_COEF_SRCE 0x28
#define DPS368_ID           0x10
#define ZTS8031_ID          0x11
#define MEAS_MODE_MASK      0x07
#define ZTS8031_TMP_EXT     0x08
#define CONTINUOUS_PT      0x07
#define RATE_4HZ_OSR_8     0x23
#define SCALE_OSR_8        7864320.0f
#define DPS368_TIMEOUT_MS    100

static const char *TAG = "barometer";

typedef struct {
    int16_t c0;
    int16_t c1;
    int32_t c00;
    int32_t c10;
    int16_t c01;
    int16_t c11;
    int16_t c20;
    int16_t c21;
    int16_t c30;
    int16_t c31;
    int16_t c40;
} dps368_calib_t;

struct dps368_dev_t {
    i2c_master_dev_handle_t i2c_dev;
    dps368_calib_t calib;
    bool restore_pending;
    bool extended_compensation;
    bool sample_logged;
    uint8_t awake_mode;
    uint8_t product_id;
};

static int32_t sign_extend(uint32_t value, unsigned bits)
{
    const uint32_t sign = 1U << (bits - 1U);
    return (int32_t)((value ^ sign) - sign);
}

static esp_err_t read_regs(dps368_handle_t handle, uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(handle->i2c_dev, &reg, 1, data, len, DPS368_TIMEOUT_MS);
}

static esp_err_t write_reg(dps368_handle_t handle, uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(handle->i2c_dev, data, sizeof(data), DPS368_TIMEOUT_MS);
}

static esp_err_t write_verify(dps368_handle_t handle, uint8_t reg, uint8_t value, uint8_t mask)
{
    ESP_RETURN_ON_ERROR(write_reg(handle, reg, value), TAG, "write configuration");
    uint8_t actual = 0;
    ESP_RETURN_ON_ERROR(read_regs(handle, reg, &actual, 1), TAG, "read configuration");
    return (actual & mask) == (value & mask) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static uint8_t mode_mask(dps368_handle_t handle)
{
    return MEAS_MODE_MASK | (handle->extended_compensation ? ZTS8031_TMP_EXT : 0);
}

static bool supported_product(uint8_t id)
{
    return id == DPS368_ID || id == ZTS8031_ID;
}

static esp_err_t wait_until_ready(dps368_handle_t handle)
{
    uint8_t status = 0;
    for (int retry = 0; retry < 20; ++retry) {
        ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_MEAS_CFG, &status, 1),
                            TAG, "read startup state");
        if ((status & 0xC0) == 0xC0) {
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGE(TAG, "startup timeout, MEAS_CFG=0x%02X", status);
    return ESP_ERR_TIMEOUT;
}

/* VCC_RTC remains live across shutdown. Standby does not clear the last
 * ready flags. Drain them before restarting so a stale pair never becomes
 * the first relative-altitude reference. */
static esp_err_t discard_retained_sample(dps368_handle_t handle)
{
    uint8_t status, old[6];
    ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_MEAS_CFG, &status, 1), TAG, "ready flags");
    return (status & 0x30) ? read_regs(handle, DPS368_REG_PSR_B2, old, sizeof(old)) : ESP_OK;
}

static esp_err_t read_calibration(dps368_handle_t handle)
{
    uint8_t c[22];
    const bool extended = handle->extended_compensation;
    const size_t size = extended ? sizeof(c) : 18;
    ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_COEF, c, size), TAG, "read coefficients");
    uint8_t any_set = 0, any_cleared = 0;
    for (size_t i = 0; i < size; ++i) {
        any_set |= c[i];
        any_cleared |= (uint8_t)~c[i];
    }
    ESP_RETURN_ON_FALSE(any_set && any_cleared, ESP_ERR_INVALID_RESPONSE, TAG, "empty coefficients");
    handle->calib.c0 = (int16_t)sign_extend(((uint16_t)c[0] << 4) | (c[1] >> 4), 12);
    handle->calib.c1 = (int16_t)sign_extend(((uint16_t)(c[1] & 0x0F) << 8) | c[2], 12);
    handle->calib.c00 = sign_extend(((uint32_t)c[3] << 12) | ((uint32_t)c[4] << 4) | (c[5] >> 4), 20);
    handle->calib.c10 = sign_extend(((uint32_t)(c[5] & 0x0F) << 16) | ((uint32_t)c[6] << 8) | c[7], 20);
    handle->calib.c01 = (int16_t)(((uint16_t)c[8] << 8) | c[9]);
    handle->calib.c11 = (int16_t)(((uint16_t)c[10] << 8) | c[11]);
    handle->calib.c20 = (int16_t)(((uint16_t)c[12] << 8) | c[13]);
    handle->calib.c21 = (int16_t)(((uint16_t)c[14] << 8) | c[15]);
    handle->calib.c30 = (int16_t)(((uint16_t)c[16] << 8) | c[17]);
    if (extended) {
        /* ZTS8031 ES-1.0 p.28: two signed, big-endian words at 0x22..0x25.
         * The 12-bit packing used for c0/c1 does not apply here. */
        handle->calib.c31 = (int16_t)sign_extend(((uint16_t)c[18] << 8) | c[19], 16);
        handle->calib.c40 = (int16_t)sign_extend(((uint16_t)c[20] << 8) | c[21], 16);
    }
    return ESP_OK;
}

esp_err_t dps368_new(i2c_master_bus_handle_t bus, dps368_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(bus && out_handle, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    *out_handle = NULL;
    dps368_handle_t handle = calloc(1, sizeof(*handle));
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_NO_MEM, TAG, "no memory");
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = DPS368_I2C_ADDRESS,
        .scl_speed_hz = 400000,
    };
    esp_err_t ret = i2c_master_bus_add_device(bus, &cfg, &handle->i2c_dev);
    if (ret != ESP_OK) {
        free(handle);
        return ret;
    }

    ret = read_regs(handle, DPS368_REG_PRODUCT, &handle->product_id, 1);
    if (ret != ESP_OK || !supported_product(handle->product_id)) {
        /* SDO low selects 0x76. Probe only the ID, never configure a
         * different peripheral just because its address ACKs. */
        ret = i2c_master_bus_rm_device(handle->i2c_dev);
        if (ret != ESP_OK) { free(handle); return ret; }
        handle->i2c_dev = NULL;
        cfg.device_address = 0x76;
        ret = i2c_master_bus_add_device(bus, &cfg, &handle->i2c_dev);
        if (ret != ESP_OK) { free(handle); return ret; }
        ESP_GOTO_ON_ERROR(read_regs(handle, DPS368_REG_PRODUCT, &handle->product_id, 1),
                          fail, TAG, "read product ID");
    }
    if (!supported_product(handle->product_id)) {
        ESP_LOGW(TAG, "unsupported pressure sensor at 0x%02X, ID=0x%02X",
                 cfg.device_address, handle->product_id);
        ret = ESP_ERR_NOT_SUPPORTED;
        goto fail;
    }
    handle->extended_compensation = handle->product_id == ZTS8031_ID;
    ESP_GOTO_ON_ERROR(wait_until_ready(handle), fail, TAG, "wait for sensor and coefficients");
    ESP_GOTO_ON_ERROR(read_calibration(handle), fail, TAG, "read calibration");

    const bool extended = handle->extended_compensation;
    /* The telemetry consumer takes one pair every 250 ms. */
    uint8_t temperature_config = RATE_4HZ_OSR_8;
    if (!extended) {
        uint8_t coef_source = 0;
        ESP_GOTO_ON_ERROR(read_regs(handle, DPS368_REG_COEF_SRCE, &coef_source, 1),
                          fail, TAG, "read temp source");
        temperature_config |= coef_source & 0x80;
    }
    /* Standby before changing rates. ZTS8031 selects the internal temperature
     * sensor through MEAS_CFG[3], while DPS368 uses TMP_CFG[7]. */
    ESP_GOTO_ON_ERROR(write_verify(handle, DPS368_REG_MEAS_CFG, 0, mode_mask(handle)),
                      fail, TAG, "enter standby for configuration");
    ESP_GOTO_ON_ERROR(write_verify(handle, DPS368_REG_PRS_CFG, RATE_4HZ_OSR_8, extended ? 0xFF : 0x7F),
                      fail, TAG, "pressure config");
    ESP_GOTO_ON_ERROR(write_verify(handle, DPS368_REG_TMP_CFG, temperature_config, 0xFF),
                      fail, TAG, "temperature config");
    ESP_GOTO_ON_ERROR(write_verify(handle, DPS368_REG_CFG, 0, 0x0F), fail, TAG, "shift config");
    ESP_GOTO_ON_ERROR(discard_retained_sample(handle), fail, TAG, "flush retained sample");
    ESP_GOTO_ON_ERROR(write_verify(handle, DPS368_REG_MEAS_CFG, CONTINUOUS_PT, mode_mask(handle)),
                      fail, TAG, "continuous mode");

    ESP_LOGI(TAG, "%s protocol at 0x%02X, ID=0x%02X, c31=%d c40=%d",
             extended ? "ZTS8031" : "DPS368",
             cfg.device_address, handle->product_id, handle->calib.c31, handle->calib.c40);
    *out_handle = handle;
    return ESP_OK;

fail:
    i2c_master_bus_rm_device(handle->i2c_dev);
    free(handle);
    return ret;
}

esp_err_t dps368_del(dps368_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    esp_err_t err = i2c_master_bus_rm_device(handle->i2c_dev);
    free(handle);
    return err;
}

esp_err_t dps368_read(dps368_handle_t handle, dps368_sample_t *sample)
{
    ESP_RETURN_ON_FALSE(handle && sample, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    ESP_RETURN_ON_FALSE(!handle->restore_pending, ESP_ERR_INVALID_STATE, TAG, "sensor asleep/restoration pending");
    uint8_t ready = 0;
    ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_MEAS_CFG, &ready, 1), TAG, "read ready state");
    if ((ready & 0x30) != 0x30) return ESP_ERR_NOT_FINISHED;

    uint8_t raw[6];
    ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_PSR_B2, raw, sizeof(raw)), TAG, "read sample");
    const int32_t p_raw = sign_extend(((uint32_t)raw[0] << 16) | ((uint32_t)raw[1] << 8) | raw[2], 24);
    const int32_t t_raw = sign_extend(((uint32_t)raw[3] << 16) | ((uint32_t)raw[4] << 8) | raw[5], 24);
    const float p = p_raw / SCALE_OSR_8;
    const float t = t_raw / SCALE_OSR_8;
    const dps368_calib_t *c = &handle->calib;

    const float temperature = c->c0 * 0.5f + c->c1 * t;
    const float pressure = c->c00 + p * (c->c10 + p * (c->c20 + p * (c->c30 + p * c->c40))) +
                           t * (c->c01 + p * (c->c11 + p * (c->c21 + p * c->c31)));
    if (!isfinite(temperature) || !isfinite(pressure) || pressure <= 0 ||
        (handle->extended_compensation && (pressure < 30000 || pressure > 120000)))
        return ESP_ERR_INVALID_RESPONSE;
    *sample = (dps368_sample_t){.temperature_c = temperature, .pressure_pa = pressure,
                               .product_id = handle->product_id,
                               .extended_compensation = handle->extended_compensation};
    if (!handle->sample_logged) {
        ESP_LOGI(TAG, "first sample ID=0x%02X pressure_pa=%.1f temperature_c=%.2f",
                 handle->product_id, (double)pressure, (double)temperature);
        handle->sample_logged = true;
    }
    return ESP_OK;
}

esp_err_t dps368_set_sleep(dps368_handle_t handle, bool sleep)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    if (sleep && !handle->restore_pending) {
        uint8_t old = 0;
        ESP_RETURN_ON_ERROR(read_regs(handle, DPS368_REG_MEAS_CFG, &old, 1), TAG, "save measurement mode");
        handle->awake_mode = old & mode_mask(handle);
        handle->restore_pending = true;
    }
    if (!sleep && !handle->restore_pending) return ESP_OK;
    if (!sleep) ESP_RETURN_ON_ERROR(discard_retained_sample(handle), TAG, "flush stale sample");
    /* Bits 2:0 stop conversions; bit 3 is the ZTS8031 temperature input. */
    const uint8_t mode = sleep ? handle->awake_mode & (uint8_t)~MEAS_MODE_MASK : handle->awake_mode;
    ESP_RETURN_ON_ERROR(write_verify(handle, DPS368_REG_MEAS_CFG, mode, mode_mask(handle)),
                        TAG, "set measurement mode");
    if (sleep) {
        /* Allow an in-flight 8x conversion to finish before cutting MCU power. */
        vTaskDelay(pdMS_TO_TICKS(20));
    } else {
        handle->restore_pending = false;
    }
    return ESP_OK;
}
