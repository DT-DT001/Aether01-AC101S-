#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "qmi8658a.h"
#include "dps368.h"
#include "freertos/FreeRTOS.h"

struct test_i2c { uint8_t reg[256]; };
static struct test_i2c imu, baro;
static unsigned reads[2][256], writes[2][256], delays;
static TickType_t ticks;
static int failing_reg = -1, dropped_reg = -1, failing_read = -1;
static int selected;
static unsigned imu_burst_crossings;
static size_t baro_calibration_bytes;
static unsigned baro_address;

enum {
    IMU_CTRL9 = 0x0A,
    IMU_CAL1_L = 0x0B,
    IMU_STATUSINT = 0x2D,
    IMU_CMD_DONE = 0x80,
    IMU_CMD_SET_RPU = 0x11,
    IMU_RPU_DISABLE = 0x08,
};

typedef enum { CMD_IDLE, CMD_EXECUTING, CMD_DONE, CMD_ACKNOWLEDGING } imu_command_phase_t;
typedef enum {
    RPU_NO_FAULT, RPU_LOST_COMMAND_ACK, RPU_LOST_HOST_ACK, RPU_LOST_STATUS_READ,
    RPU_DROPPED_COMMAND, RPU_DROPPED_HOST_ACK,
} imu_command_fault_t;

static struct {
    imu_command_phase_t phase;
    imu_command_fault_t fault;
    TickType_t transition_at;
    unsigned commands, acknowledgments;
    bool disabled;
} imu_rpu;

static void update_imu_command(void)
{
    if ((int32_t)(ticks - imu_rpu.transition_at) < 0) return;
    if (imu_rpu.phase == CMD_EXECUTING) {
        imu_rpu.disabled = (imu.reg[IMU_CAL1_L] & IMU_RPU_DISABLE) != 0;
        imu.reg[IMU_STATUSINT] |= IMU_CMD_DONE;
        imu_rpu.phase = CMD_DONE;
    } else if (imu_rpu.phase == CMD_ACKNOWLEDGING) {
        imu.reg[IMU_STATUSINT] &= (uint8_t)~IMU_CMD_DONE;
        imu_rpu.phase = CMD_IDLE;
    }
}

static bool take_imu_fault(imu_command_fault_t fault)
{
    if (imu_rpu.fault != fault) return false;
    imu_rpu.fault = RPU_NO_FAULT;
    return true;
}

static esp_err_t write_imu_command(uint8_t reg, uint8_t value)
{
    update_imu_command();
    assert((imu.reg[2] & 0x19) == 0 && (imu.reg[8] & 3) == 0);
    if (reg == IMU_CAL1_L) {
        assert(imu_rpu.phase == CMD_IDLE && (value == 0 || value == IMU_RPU_DISABLE));
        imu.reg[reg] = value;
        return ESP_OK;
    }
    assert(reg == IMU_CTRL9);
    if (value == IMU_CMD_SET_RPU) {
        assert(imu_rpu.phase == CMD_IDLE && !(imu.reg[IMU_STATUSINT] & IMU_CMD_DONE));
        ++imu_rpu.commands;
        if (take_imu_fault(RPU_DROPPED_COMMAND)) return ESP_OK;
        imu_rpu.phase = CMD_EXECUTING;
        imu_rpu.transition_at = ticks + 2;
        return take_imu_fault(RPU_LOST_COMMAND_ACK) ? ESP_FAIL : ESP_OK;
    }
    assert(value == 0);
    /* ACK is idempotent. A retry may follow a lost ACK after completion. */
    if (imu_rpu.phase == CMD_DONE) {
        if (take_imu_fault(RPU_DROPPED_HOST_ACK)) return ESP_OK;
        ++imu_rpu.acknowledgments;
        imu_rpu.phase = CMD_ACKNOWLEDGING;
        imu_rpu.transition_at = ticks + 2;
    }
    return take_imu_fault(RPU_LOST_HOST_ACK) ? ESP_FAIL : ESP_OK;
}

static void set_imu_counter(uint32_t value)
{
    for (unsigned i = 0; i < 3; ++i) imu.reg[0x30 + i] = (uint8_t)(value >> (8 * i));
}

static bool foreign_at_primary;
static unsigned device_index(i2c_master_dev_handle_t d) { assert(d == &imu || d == &baro); return d == &imu ? 0 : 1; }
TickType_t xTaskGetTickCount(void) { return ticks; }
void vTaskDelay(TickType_t t) { delays += t; ticks += t; }
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t b, const i2c_device_config_t *c, i2c_master_dev_handle_t *d)
{
    assert(b && c && d && c->scl_speed_hz == 400000);
    *d = c->device_address == 0x6B ? &imu : &baro;
    if (*d == &baro) baro_address = c->device_address;
    return ESP_OK;
}
esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t d) { (void)device_index(d); return ESP_OK; }
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t d, const uint8_t *cmd, size_t n, uint8_t *out, size_t bytes, int timeout)
{
    const unsigned i = device_index(d); assert(cmd && n == 1 && out);
    const uint8_t r = cmd[0]; ++reads[i][r];
    if (i == 1 && baro_address == 0x77 && foreign_at_primary) {
        assert(r == 0x0D && bytes == 1);
        *out = 0x60;
        return ESP_OK;
    }
    if (i == 1 && r == 0x10) baro_calibration_bytes = bytes;
    if (i == 0 && r == IMU_STATUSINT) {
        assert(bytes == 1 && timeout > 0 && timeout <= 12);
        update_imu_command();
        if (imu_rpu.phase == CMD_DONE && take_imu_fault(RPU_LOST_STATUS_READ)) return ESP_FAIL;
    } else {
        assert(timeout == 100 || (i == 0 && timeout == 12 &&
                                    ((r == 0x30 && bytes == 3) || (r == 0x35 && bytes == 12))));
    }
    if ((int)i == selected && r == failing_read) { failing_read = -1; return ESP_FAIL; }
    memcpy(out, &d->reg[r], bytes);
    if (i == 1 && r == 0 && bytes == 6) baro.reg[8] &= (uint8_t)~0x30;
    if (i == 0 && r == 0x35 && timeout == 12 && imu_burst_crossings) {
        --imu_burst_crossings;
        ++imu.reg[0x30];
    }
    return ESP_OK;
}
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t d, const uint8_t *cmd, size_t n, int timeout)
{
    assert(!(d == &baro && baro_address == 0x77 && foreign_at_primary));
    const unsigned i = device_index(d); assert(cmd && n == 2);
    const uint8_t r = cmd[0]; ++writes[i][r];
    if (i == 0 && (r == IMU_CTRL9 || r == IMU_CAL1_L)) {
        assert(timeout > 0 && timeout <= 12);
        return write_imu_command(r, cmd[1]);
    }
    assert(timeout == 100);
    if ((int)i == selected && r == failing_reg) {
        failing_reg = -1; d->reg[r] = cmd[1]; return ESP_FAIL; /* Applied despite lost ACK. */
    }
    if ((int)i == selected && r == dropped_reg) { dropped_reg = -1; return ESP_OK; }
    if (i && r == 8) {
        const uint8_t writable = (d->reg[0x0D] & 0x0F) == 1 ? 0x0F : 0x07;
        assert(!(cmd[1] & (uint8_t)~writable));
        d->reg[r] = (d->reg[r] & (uint8_t)~writable) | cmd[1];
    }
    else d->reg[r] = cmd[1];
    return ESP_OK;
}

static const int16_t level[3] = {0, 0, 8192};
static const int16_t offset[3] = {34, -20, 9};

static void set_axis(unsigned reg, int16_t count)
{
    imu.reg[reg] = (uint16_t)count & 0xffU;
    imu.reg[reg + 1] = (uint16_t)count >> 8;
}

static qmi8658a_sample_t imu_sample(qmi8658a_handle_t handle, TickType_t elapsed,
                                   const int16_t accel[3], const int16_t gyro[3])
{
    ticks += elapsed;
    for (unsigned axis = 0; axis < 3; ++axis) {
        set_axis(0x35 + axis * 2, accel[axis]);
        set_axis(0x3B + axis * 2, gyro[axis]);
    }
    qmi8658a_sample_t sample;
    assert(qmi8658a_read(handle, &sample) == ESP_OK);
    for (unsigned axis = 0; axis < 3; ++axis) {
        assert(sample.gyro_raw_dps[axis] == gyro[axis] / 64.0f);
        assert(sample.gyro_dps[axis] == sample.gyro_raw_dps[axis] - sample.gyro_bias_dps[axis]);
    }
    return sample;
}

static qmi8658a_handle_t fresh_imu(void)
{
    qmi8658a_handle_t handle = NULL;
    selected = 0;
    assert(qmi8658a_new(&imu, &handle) == ESP_OK);
    return handle;
}

static void test_rpu_standby_contract(void)
{
    qmi8658a_handle_t handle = fresh_imu();
    const unsigned commands = imu_rpu.commands;
    assert(qmi8658a_prepare_power_off(NULL, false) == ESP_ERR_INVALID_ARG);
    assert(qmi8658a_set_sleep(handle, true) == ESP_OK);
    assert(imu.reg[2] == 0x41 && imu.reg[8] == 0x00 && !imu_rpu.disabled);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
    assert(qmi8658a_prepare_power_off(handle, false) == ESP_OK);
    assert(imu.reg[2] == 0x41 && imu.reg[8] == 0x00 && !imu_rpu.disabled);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
#if !CONFIG_AETHER_QMI_SHUTDOWN_RPU_TEST
    assert(qmi8658a_prepare_power_off(handle, true) == ESP_ERR_NOT_SUPPORTED);
    assert(imu.reg[2] == 0x40 && imu.reg[8] == 0x03);
#endif
    assert(imu_rpu.commands == commands && imu_rpu.phase == CMD_IDLE);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI ordinary standby and normal software power-off do not issue pull-up commands");
}

#if CONFIG_AETHER_QMI_SHUTDOWN_RPU_TEST
static void simulate_retained_cmd_done(void)
{
    assert(imu_rpu.phase == CMD_IDLE);
    imu_rpu.phase = CMD_DONE;
    imu.reg[IMU_STATUSINT] |= IMU_CMD_DONE;
}

static void test_rpu_power_off_and_restart(void)
{
    qmi8658a_handle_t handle = fresh_imu();
    const unsigned commands = imu_rpu.commands;
    const unsigned acknowledgments = imu_rpu.acknowledgments;
    simulate_retained_cmd_done();
    assert(qmi8658a_prepare_power_off(handle, true) == ESP_OK);
    assert(imu_rpu.disabled && imu_rpu.phase == CMD_IDLE);
    assert(imu_rpu.commands == commands + 1 && imu_rpu.acknowledgments == acknowledgments + 2);
    assert(imu.reg[2] == 0x41 && imu.reg[8] == 0x00);
    qmi8658a_sample_t sample;
    assert(qmi8658a_read(handle, &sample) == ESP_ERR_INVALID_STATE);

    /* Keep sensor registers and RPU state while replacing the MCU handle. */
    assert(qmi8658a_del(handle) == ESP_OK);
    simulate_retained_cmd_done();
    handle = fresh_imu();
    assert(imu.reg[2] == 0x40 && imu.reg[8] == 0x03);
    assert(!imu_rpu.disabled && imu_rpu.phase == CMD_IDLE);
    assert(imu_rpu.commands == commands + 2 && imu_rpu.acknowledgments == acknowledgments + 4);

    /* Upgrading an already sleeping sensor must keep the original snapshot. */
    imu.reg[2] = 0x58;
    imu.reg[8] = 0xA3;
    assert(qmi8658a_set_sleep(handle, true) == ESP_OK);
    assert(qmi8658a_prepare_power_off(handle, true) == ESP_OK);
    assert(imu_rpu.disabled && imu.reg[2] == 0x41 && imu.reg[8] == 0xA0);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_ERR_INVALID_STATE);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
    assert(!imu_rpu.disabled && imu_rpu.phase == CMD_IDLE);
    assert(imu.reg[2] == 0x58 && imu.reg[8] == 0xA3);
    assert(qmi8658a_read(handle, &sample) == ESP_OK);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI full power-off clears stale commands, restores retained startup, and upgrades screen standby");
}

static void test_rpu_power_off_failures(void)
{
    static const imu_command_fault_t faults[] = {
        RPU_LOST_COMMAND_ACK, RPU_LOST_HOST_ACK, RPU_LOST_STATUS_READ, RPU_DROPPED_COMMAND,
        RPU_DROPPED_HOST_ACK,
    };
    qmi8658a_handle_t handle = fresh_imu();
    qmi8658a_sample_t sample;
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i) {
        imu_rpu.fault = faults[i];
        const TickType_t started = ticks;
        const esp_err_t result = qmi8658a_prepare_power_off(handle, true);
        assert(imu_rpu.fault == RPU_NO_FAULT);
        if (faults[i] == RPU_DROPPED_COMMAND || faults[i] == RPU_DROPPED_HOST_ACK) {
            assert(result == ESP_ERR_TIMEOUT);
            assert(ticks - started >= 50 && ticks - started <= 130);
        } else {
            assert(result == ESP_OK);
            assert(imu_rpu.disabled && imu_rpu.phase == CMD_IDLE && (imu.reg[2] & 1));
        }
        assert(qmi8658a_read(handle, &sample) == ESP_ERR_INVALID_STATE);
        assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
        assert(!imu_rpu.disabled && imu_rpu.phase == CMD_IDLE);
        assert(imu.reg[2] == 0x40 && imu.reg[8] == 0x03);
        assert(qmi8658a_read(handle, &sample) == ESP_OK);
    }

    assert(qmi8658a_prepare_power_off(handle, true) == ESP_OK);
    imu_rpu.fault = RPU_DROPPED_COMMAND;
    assert(qmi8658a_set_sleep(handle, false) == ESP_ERR_TIMEOUT);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_ERR_INVALID_STATE);
    assert((imu.reg[8] & 3) == 0 && imu_rpu.disabled);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
    assert(imu.reg[2] == 0x40 && imu.reg[8] == 0x03);
    assert(!imu_rpu.disabled && imu_rpu.phase == CMD_IDLE);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI full-off command, reply and read failures allow rollback and keep failed wakes gated");
}
#endif

static void test_fresh_imu_burst(void)
{
    qmi8658a_handle_t handle = fresh_imu();
    qmi8658a_sample_t sample;
    set_imu_counter(0xFFFFFF);
    set_axis(0x3B, 64);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
    assert(sample.gyro_raw_dps[0] == 1.0f);

    set_axis(0x3B, 128);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_ERR_NOT_FINISHED);
    assert(sample.gyro_raw_dps[0] == 1.0f);
    set_imu_counter(0);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
    assert(sample.gyro_raw_dps[0] == 2.0f);

    set_imu_counter(1);
    set_axis(0x3B, 192);
    imu_burst_crossings = 1;
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
    assert(sample.gyro_raw_dps[0] == 3.0f);
    set_imu_counter(3);
    set_axis(0x3B, 256);
    imu_burst_crossings = 3;
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_ERR_NOT_FINISHED);
    assert(imu_burst_crossings == 1 && sample.gyro_raw_dps[0] == 3.0f);
    imu_burst_crossings = 0;
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK && sample.gyro_raw_dps[0] == 4.0f);

    failing_read = 0x30;
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_FAIL && sample.gyro_raw_dps[0] == 4.0f);
    assert(qmi8658a_set_sleep(handle, true) == ESP_OK);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_ERR_INVALID_STATE);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
    assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI fast reads reject duplicates and crossed bursts, retry at most once, wrap and reset across sleep");
}

static void test_manual_gyro_zero(void)
{
    const int16_t flat[] = {-485, -363, 7408};
    const int16_t tilted[] = {-285, -363, 7408};
    const int16_t motion[] = {620, 155, 4};
    const int16_t over_limit[] = {800, 155, 4};
    const int16_t yaw[] = {568, 155, 200};
    const int16_t still[] = {568, 155, 4};
    qmi8658a_handle_t handle = fresh_imu();
    const float old_bias[] = {5.0f, 2.0f, 0.0f};
    assert(qmi8658a_set_gyro_bias(handle, old_bias) == ESP_OK);
    qmi8658a_set_gyro_auto_bias(handle, false);

    qmi8658a_gyro_zero_t window = {0};
    qmi8658a_sample_t sample = imu_sample(handle, 20, flat, yaw);
    assert(!qmi8658a_gyro_zero_add(&window, &sample) && window.samples == 0);
    sample = imu_sample(handle, 20, flat, over_limit);
    assert(!qmi8658a_gyro_zero_add(&window, &sample) && window.samples == 0);
    for (unsigned i = 0; i < 251; ++i) {
        int16_t raw[3] = {still[0] + (int16_t)(i & 1), still[1], still[2]};
        sample = imu_sample(handle, 20, flat, raw);
        assert(sample.gyro_bias_valid && sample.gyro_bias_dps[0] == old_bias[0]);
        assert(qmi8658a_gyro_zero_add(&window, &sample));
    }
    assert(window.samples == 251 && fabsf(window.bias_dps[0] - 8.8828f) < 0.001f);
    sample = imu_sample(handle, 20, tilted, still);
    assert(!qmi8658a_gyro_zero_add(&window, &sample) && window.samples == 251);
    sample = imu_sample(handle, 20, flat, motion);
    assert(!qmi8658a_gyro_zero_add(&window, &sample) && window.samples == 251);
    assert(qmi8658a_set_gyro_bias(handle, window.bias_dps) == ESP_OK);
    assert(qmi8658a_set_gyro_bias(handle, (float[]){NAN, 0, 0}) == ESP_ERR_INVALID_ARG);
    assert(qmi8658a_set_gyro_bias(handle, (float[]){13.0f, 0, 0}) == ESP_ERR_INVALID_ARG);
    qmi8658a_set_gyro_auto_bias(handle, true);
    sample = imu_sample(handle, 20, flat, still);
    assert(sample.gyro_bias_valid && fabsf(sample.gyro_dps[0]) < 0.01f);
    assert(sample.gyro_dps[1] == 0.0f && sample.gyro_dps[2] == 0.0f);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS measured AC101S zero-rate mean, movement rejection, durable bias validation and corrected axes");
}

static void test_large_gyro_bias(void)
{
    const int16_t bench_accel[3] = {301, 541, 7934};
    const int16_t bench_gyro[3] = {116, 420, 15};
    qmi8658a_handle_t handle = fresh_imu();
    qmi8658a_sample_t sample;
    for (unsigned i = 0; i <= 60; ++i) {
        sample = imu_sample(handle, 20, bench_accel, bench_gyro);
        assert(sample.gyro_bias_valid == (i == 60));
        assert(sample.gyro_stationary == (i == 60));
    }
    for (unsigned axis = 0; axis < 3; ++axis) {
        assert(sample.gyro_bias_dps[axis] == bench_gyro[axis] / 64.0f);
        assert(sample.gyro_dps[axis] == 0.0f);
    }

    /* The same learned sensor-frame bias can be parallel to gravity after a
     * reorientation. Requalification uses the residual, not the cold gate. */
    const int16_t side[3] = {0, 8192, 0};
    for (unsigned i = 0; i <= 60; ++i) {
        sample = imu_sample(handle, 20, side, bench_gyro);
        assert(sample.gyro_bias_valid);
        assert(sample.gyro_stationary == (i == 60));
    }
    assert(qmi8658a_del(handle) == ESP_OK);

    handle = fresh_imu();
    const int16_t transverse_gyro[3] = {0, 420, 0};
    for (unsigned i = 0; i < 150; ++i) {
        /* Gravity in sensor coordinates during a 6.5625 dps turn about Y. */
        const float angle = i * 0.02f * (420.0f / 64.0f) * (3.14159265f / 180.0f);
        const int16_t rotated[3] = {
            (int16_t)lroundf(-8192.0f * sinf(angle)), 0, (int16_t)lroundf(8192.0f * cosf(angle)),
        };
        sample = imu_sample(handle, 20, rotated, transverse_gyro);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    const int16_t yaw[3] = {0, 0, -420};
    const int16_t over_limit[3] = {0, 800, 0};
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, level, yaw);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, level, over_limit);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI measured cold bias, reorientation, sustained tilt rotation, large yaw and raw bias ceiling");
}

static void test_ac101s_gravity_magnitude(void)
{
    /* COM40 edge-touch diagnostic. The flat board reported accel
     * -580/-435/8868 mm/s², mean magnitude 8896 mm/s², and gyro near
     * 8873/2413/-6 mdps. Reconstruct register counts and replay slight jitter
     * within the observed range for a full calibration window. */
    const int16_t measured_accel[3] = {-485, -363, 7408};
    const int16_t measured_gyro[3] = {568, 154, 0};
    qmi8658a_handle_t handle = fresh_imu();
    qmi8658a_sample_t sample;
    for (unsigned i = 0; i <= 60; ++i) {
        const int jitter = (int)(i % 7) - 3;
        ticks += 20;
        set_imu_counter(i * 5U);
        for (unsigned axis = 0; axis < 3; ++axis) {
            set_axis(0x35 + axis * 2, measured_accel[axis]);
            set_axis(0x3B + axis * 2, (int16_t)(measured_gyro[axis] + jitter));
        }
        assert(qmi8658a_read_fresh(handle, &sample) == ESP_OK);
        assert(sample.gyro_bias_valid == (i == 60));
        assert(sample.gyro_stationary == (i == 60));
    }
    const float a = hypotf(hypotf(sample.accel_mps2[0], sample.accel_mps2[1]), sample.accel_mps2[2]);
    assert(a > 8.88f && a < 8.91f);
    for (unsigned axis = 0; axis < 3; ++axis) {
        assert(fabsf(sample.gyro_bias_dps[axis] - measured_gyro[axis] / 64.0f) < 0.005f);
        assert(fabsf(sample.gyro_dps[axis]) < 0.05f);
    }
    assert(qmi8658a_del(handle) == ESP_OK);

    handle = fresh_imu();
    const int16_t too_low[3] = {0, 0, 7059}; /* 8.45 m/s² */
    const int16_t too_high[3] = {0, 0, 8900};
    const int16_t moving_accel[3] = {-245, -363, 7408};
    const int16_t yaw[3] = {0, 0, 192};
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, too_low, measured_gyro);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, too_high, measured_gyro);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, measured_accel, yaw);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, (i & 1U) ? measured_accel : moving_accel, measured_gyro);
        assert(!sample.gyro_bias_valid && !sample.gyro_stationary);
    }
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI COM40 8.9 m/s² cold calibration after 1.2s; low/high acceleration, yaw and direction-change guards");
}

static void test_gyro_calibration(void)
{
    qmi8658a_handle_t handle = fresh_imu();
    qmi8658a_sample_t sample;
    ticks = UINT32_MAX - 500;
    for (unsigned i = 0; i <= 60; ++i) {
        const int16_t noisy[] = {offset[0] + (int)(i % 5) - 2, offset[1], offset[2]};
        sample = imu_sample(handle, 20, level, noisy);
        assert(sample.gyro_bias_valid == (i == 60));
        assert(sample.gyro_stationary == (i == 60));
        if (i < 60) assert(sample.gyro_dps[0] == sample.gyro_raw_dps[0]);
    }
    assert(fabsf(sample.accel_mps2[2] - 9.80665f) < .0001f);
    for (unsigned axis = 0; axis < 3; ++axis) {
        assert(fabsf(sample.gyro_bias_dps[axis] - offset[axis] / 64.0f) < .001f);
        assert(fabsf(sample.gyro_dps[axis]) < .035f);
    }
    puts("PASS QMI gyro stationary qualification across tick wrap, all three axes and raw/bias/corrected sample diagnostics");

    float learned[3];
    memcpy(learned, sample.gyro_bias_dps, sizeof(learned));
    const int16_t turning[3] = {offset[0], offset[1], offset[2] + 65};
    const int16_t tilted[3] = {8192, 0, 0};
    for (unsigned i = 0; i < 150; ++i) {
        sample = imu_sample(handle, 20, level, turning);
        assert(sample.gyro_bias_valid && !sample.gyro_stationary);
        assert(!memcmp(learned, sample.gyro_bias_dps, sizeof(learned)));
    }
    for (unsigned i = 0; i < 150; ++i) {
        sample = imu_sample(handle, 20, (i & 1U) ? level : tilted, offset);
        assert(!sample.gyro_stationary && !memcmp(learned, sample.gyro_bias_dps, sizeof(learned)));
    }
    puts("PASS QMI learned bias freezes on residual rotation and gravity-direction motion at constant acceleration magnitude");

    const int16_t drift[3] = {offset[0] + 12, offset[1] - 6, offset[2] + 4};
    for (unsigned i = 0; i <= 60; ++i) {
        sample = imu_sample(handle, i == 0 ? 101 : 20, level, drift);
        assert(!memcmp(learned, sample.gyro_bias_dps, sizeof(learned)));
    }
    assert(sample.gyro_stationary);
    sample = imu_sample(handle, 20, level, drift);
    assert(sample.gyro_bias_dps[0] > learned[0] && sample.gyro_bias_dps[0] - learned[0] < .002f);
    for (unsigned i = 0; i < 1500; ++i) sample = imu_sample(handle, 20, level, drift);
    for (unsigned axis = 0; axis < 3; ++axis) assert(fabsf(sample.gyro_dps[axis]) < .002f);
    puts("PASS QMI requalification preserves prior estimate, then tracks drift with bounded time-scaled correction");

    memcpy(learned, sample.gyro_bias_dps, sizeof(learned));
    sample = imu_sample(handle, 101, level, drift);
    assert(sample.gyro_bias_valid && !sample.gyro_stationary);
    for (unsigned i = 0; i < 59; ++i) sample = imu_sample(handle, 20, level, drift);
    failing_read = 0x35;
    assert(qmi8658a_read(handle, &sample) == ESP_FAIL);
    sample = imu_sample(handle, 20, level, drift);
    assert(sample.gyro_bias_valid && !sample.gyro_stationary);
    for (unsigned i = 0; i < 60; ++i) sample = imu_sample(handle, 20, level, drift);
    assert(sample.gyro_stationary);
    assert(qmi8658a_set_sleep(handle, true) == ESP_OK);
    assert(qmi8658a_read(handle, &sample) == ESP_ERR_INVALID_STATE);
    assert(qmi8658a_set_sleep(handle, false) == ESP_OK);
    sample = imu_sample(handle, 20, level, drift);
    assert(sample.gyro_bias_valid && !sample.gyro_stationary);
    assert(!memcmp(learned, sample.gyro_bias_dps, sizeof(learned)));
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI gap, read fault and sleep reset stationary evidence without erasing the learned bias");

    handle = fresh_imu();
    const int16_t fast_turn[3] = {0, 0, 192};
    const int16_t shaking[3] = {0, 0, 9000};
    for (unsigned i = 0; i < 90; ++i) {
        sample = imu_sample(handle, 20, level, fast_turn);
        assert(!sample.gyro_bias_valid);
        sample = imu_sample(handle, 20, shaking, offset);
        assert(!sample.gyro_bias_valid);
    }
    sample = imu_sample(handle, 20, level, offset);
    for (unsigned i = 0; i < 100; ++i) sample = imu_sample(handle, 0, level, offset);
    for (unsigned i = 0; i < 38; ++i) sample = imu_sample(handle, 50, level, offset);
    assert(!sample.gyro_bias_valid); /* >1.2s, but only 39 distinct samples. */
    sample = imu_sample(handle, 50, level, offset);
    assert(sample.gyro_bias_valid && sample.gyro_stationary);
    assert(qmi8658a_del(handle) == ESP_OK);
    puts("PASS QMI movement never initializes bias and duplicate timestamps cannot qualify a sparse stationary window");
}
static void prepare_barometer(uint8_t id)
{
    static const uint8_t trim[] = {
        0x04, 0x60, 0x14, 0x18, 0x2B, 0x80, 0x07, 0xD0,
        0xFF, 0xEC, 0x00, 0x28, 0x01, 0x90, 0xFF, 0xC0, 0xFF, 0xB0,
        0xFF, 0x60, 0x06, 0x40,
    };
    memset(&baro, 0, sizeof(baro));
    baro.reg[0x08] = 0xC0;
    baro.reg[0x0D] = id;
    baro.reg[0x28] = 0x80;
    memcpy(&baro.reg[0x10], trim, sizeof(trim));
}

/* Pack the reference inputs as an MSB-first bit stream independently of the
 * byte offsets and the Horner evaluation in the production driver. */
static void pack_bits(uint8_t *out, unsigned *cursor, int32_t value, unsigned width)
{
    for (unsigned i = width; i; --i) {
        const unsigned bit = (*cursor)++;
        out[bit / 8] |= (((uint32_t)value >> (i - 1)) & 1u) << (7 - bit % 8);
    }
}

static int32_t signed_input(uint32_t *state, unsigned bits)
{
    *state = *state * 1664525u + 1013904223u;
    return (int32_t)(*state >> (32 - bits)) - (1 << (bits - 1));
}

static void test_barometer_polynomial(void)
{
    uint32_t seed = 8031368;
    double max_pa = 0, max_c = 0;
    for (unsigned k = 0; k < 20000; ++k) {
        const bool zts = (k & 1u) != 0;
        const unsigned fields = zts ? 11 : 9;
        const unsigned widths[] = {12, 12, 20, 20, 16, 16, 16, 16, 16, 16, 16};
        const int32_t rp = signed_input(&seed, 24), rt = signed_input(&seed, 24);
        const double p = rp / 7864320.0, t = rt / 7864320.0;
        int32_t c[11] = {0};
        for (unsigned j = 0; j < fields; ++j)
            c[j] = signed_input(&seed, j == 3 ? 17 : widths[j]);
        const double terms = c[3]*p + c[4]*t + c[5]*t*p + c[6]*p*p + c[7]*p*p*t +
                             c[8]*p*p*p + c[9]*p*p*p*t + c[10]*p*p*p*p;
        c[2] = (int32_t)round(76000 + signed_input(&seed, 16) - terms);
        assert(c[2] >= -524288 && c[2] < 524288);
        prepare_barometer(zts ? 0x11 : 0x10);
        memset(baro.reg + 0x10, 0, 22);
        unsigned cursor = 0;
        for (unsigned j = 0; j < fields; ++j)
            pack_bits(baro.reg + 0x10, &cursor, c[j], widths[j]);
        assert(cursor == (zts ? 176u : 144u));
        dps368_handle_t handle = NULL;
        assert(dps368_new(&baro, &handle) == ESP_OK);
        baro.reg[8] |= 0x30;
        cursor = 0;
        pack_bits(baro.reg, &cursor, rp, 24);
        pack_bits(baro.reg, &cursor, rt, 24);
        dps368_sample_t s;
        assert(dps368_read(handle, &s) == ESP_OK && s.extended_compensation == zts);
        max_pa = fmax(max_pa, fabs(s.pressure_pa - (c[2] + terms)));
        max_c = fmax(max_c, fabs(s.temperature_c - (0.5*c[0] + c[1]*t)));
        assert(dps368_del(handle) == ESP_OK);
    }
    assert(max_pa < 0.125 && max_c < 0.0005);
    printf("PASS 10000 synthetic inputs per barometer, maximum math errors %.6f Pa %.7f C\n", max_pa, max_c);
}

static void test_barometer_profiles(void)
{
    for (unsigned i = 0; i < 6; ++i) {
        const uint8_t id = (uint8_t)(0x10 | (i & 1));
        const bool extended = (id & 1) != 0;
        prepare_barometer(id);
        selected = 1;
        foreign_at_primary = i >= 4;
        if (i == 2 || i == 3) failing_read = 0x0D;
        const unsigned source_reads = reads[1][0x28];
        dps368_handle_t handle = NULL;
        assert(dps368_new(&baro, &handle) == ESP_OK);
        assert(baro_address == (i < 2 ? 0x77 : 0x76));
        assert(baro_calibration_bytes == (extended ? 22U : 18U));
        assert(baro.reg[0x06] == 0x23);
        assert(reads[1][0x28] - source_reads == (extended ? 0U : 1U));
        assert(baro.reg[0x07] == (extended ? 0x23 : 0xA3));
        assert(baro.reg[0x08] == 0xC7);
        dps368_sample_t sample;
        assert(dps368_read(handle, &sample) == ESP_ERR_NOT_FINISHED);
        baro.reg[0x08] = 0xF7;
        baro.reg[0x00] = 0x3C; /* P = 0.5, T = -0.25 at OSR 8. */
        baro.reg[0x03] = 0xE2;
        assert(dps368_read(handle, &sample) == ESP_OK);
        assert(sample.product_id == id && sample.extended_compensation == extended);
        assert(fabsf(sample.temperature_c - 30.0f) < 0.001f);
        assert(fabsf(sample.pressure_pa - (extended ? 100199.0f : 100094.0f)) < 0.02f);
        baro.reg[0x08] |= 0x30;
        baro.reg[0x00] = 0xC4; /* P = -0.5 distinguishes p^3 from p^2 in the mixed term. */
        assert(dps368_read(handle, &sample) == ESP_OK);
        assert(fabsf(sample.pressure_pa - (extended ? 98219.0f : 98124.0f)) < 0.02f);
        if (extended) {
            baro.reg[0x08] = 0xFF;
            assert(dps368_set_sleep(handle, true) == ESP_OK && baro.reg[0x08] == 0xF8);
            assert(dps368_set_sleep(handle, false) == ESP_OK && baro.reg[0x08] == 0xCF);
            assert(dps368_read(handle, &sample) == ESP_ERR_NOT_FINISHED);
        }
        assert(dps368_del(handle) == ESP_OK);
    }

    foreign_at_primary = false;
    puts("PASS unsupported ID at 0x77 receives no writes and cannot mask either barometer at 0x76");
    /* Independently expanded polynomial with signed 16-bit boundaries. */
    for (int n = 0; n < 100; ++n) {
        prepare_barometer(0x11);
        const int c31 = -32768 + n * 661, c40 = 32767 - n * 653;
        baro.reg[0x22] = (uint16_t)c31 >> 8; baro.reg[0x23] = (uint8_t)c31;
        baro.reg[0x24] = (uint16_t)c40 >> 8; baro.reg[0x25] = (uint8_t)c40;
        dps368_handle_t h = NULL;
        assert(dps368_new(&baro, &h) == ESP_OK);
        baro.reg[0x08] |= 0x30;
        baro.reg[0] = n & 1 ? 0xC4 : 0x3C;
        baro.reg[3] = n & 2 ? 0xE2 : 0x1E;
        const double p = n & 1 ? -0.5 : 0.5, t = n & 2 ? -0.25 : 0.25;
        const double expected = 99000 + 2000*p + 400*p*p - 80*p*p*p + c40*p*p*p*p
            - 20*t + 40*p*t - 64*p*p*t + c31*p*p*p*t;
        dps368_sample_t sample;
        assert(dps368_read(h, &sample) == ESP_OK && fabs(sample.pressure_pa - expected) < 0.02);
        assert(dps368_del(h) == ESP_OK);
    }
    puts("PASS ZTS8031 100 signed c31/c40 compensation vectors and SDO address fallback");
    static const uint8_t invalid[] = {0x00, 0x12, 0x20, 0x21, 0xFF};
    const unsigned configuration_writes = writes[1][0x08] + writes[1][0x06] +
                                          writes[1][0x07] + writes[1][0x09];
    dps368_handle_t broken = NULL;
    for (unsigned i = 0; i < sizeof(invalid); ++i) {
        prepare_barometer(invalid[i]);
        assert(dps368_new(&baro, &broken) == ESP_ERR_NOT_SUPPORTED && !broken);
    }
    prepare_barometer(0x11);
    memset(&baro.reg[0x10], 0xFF, 22);
    assert(dps368_new(&baro, &broken) == ESP_ERR_INVALID_RESPONSE && !broken);
    assert(configuration_writes == writes[1][0x08] + writes[1][0x06] +
                                  writes[1][0x07] + writes[1][0x09]);
    prepare_barometer(0x11);
    selected = 1;
    baro.reg[0x07] = 0;
    dropped_reg = 0x07;
    assert(dps368_new(&baro, &broken) == ESP_ERR_INVALID_RESPONSE && !broken);
    puts("PASS pressure protocol selection, both compensation polynomials, unsupported IDs, and readback");
}

int main(void)
{
    imu.reg[0] = 5; imu.reg[1] = 0x7C; imu.reg[2] = 0x41; /* Retained power-down from earlier boot. */
    prepare_barometer(0x10);
    qmi8658a_handle_t q = NULL; dps368_handle_t d = NULL;
    selected = 0; dropped_reg = 3;
    assert(qmi8658a_new(&imu, &q) == ESP_ERR_INVALID_RESPONSE && !q);
    assert(qmi8658a_new(&imu, &q) == ESP_OK && imu.reg[2] == 0x40 && imu.reg[8] == 3 && delays >= 40);
    assert(imu.reg[3] == 0x15 && imu.reg[4] == 0x55 && imu.reg[6] == 0x11);
    assert(dps368_new(&baro, &d) == ESP_OK && (baro.reg[8] & 7) == 7);
    imu.reg[2] = 0x58; imu.reg[8] = 0xA3;
    assert(qmi8658a_set_sleep(q, true) == ESP_OK && imu.reg[2] == 0x41 && imu.reg[8] == 0xA0);
    qmi8658a_sample_t qs; assert(qmi8658a_read(q, &qs) == ESP_ERR_INVALID_STATE);
    assert(qmi8658a_set_sleep(q, true) == ESP_OK); /* Does not replace awake snapshot. */
    assert(qmi8658a_set_sleep(q, false) == ESP_OK && imu.reg[2] == 0x58 && imu.reg[8] == 0xA3);
    assert(qmi8658a_read(q, &qs) == ESP_OK);
    puts("PASS real QMI driver retained-boot wake, sensor/oscillator power-down readback and exact idempotent restore");

    for (unsigned k = 0; k < 6; ++k) {
        imu.reg[2] = 0x58; imu.reg[8] = 0xA3; selected = 0;
        if (k == 0) failing_read = 2;
        if (k == 1) failing_read = 8;
        if (k == 2) dropped_reg = 8;
        if (k == 3) failing_reg = 8;
        if (k == 4) dropped_reg = 2;
        if (k == 5) failing_reg = 2;
        assert(qmi8658a_set_sleep(q, true) != ESP_OK);
        assert(qmi8658a_set_sleep(q, false) == ESP_OK && imu.reg[2] == 0x58 && imu.reg[8] == 0xA3);
    }
    selected = 0; assert(qmi8658a_set_sleep(q, true) == ESP_OK); dropped_reg = 2;
    assert(qmi8658a_set_sleep(q, false) == ESP_ERR_INVALID_RESPONSE);
    assert(qmi8658a_read(q, &qs) == ESP_ERR_INVALID_STATE);
    assert(qmi8658a_set_sleep(q, false) == ESP_OK);
    puts("PASS QMI lost ACK, dropped write, read failure and failed restore remain recoverable without stale sampling");

    selected = 1; baro.reg[8] = 0xF7;
    assert(dps368_set_sleep(d, true) == ESP_OK && baro.reg[8] == 0xF0);
    dps368_sample_t ds; assert(dps368_read(d, &ds) == ESP_ERR_INVALID_STATE);
    assert(dps368_set_sleep(d, true) == ESP_OK);
    assert(dps368_set_sleep(d, false) == ESP_OK && baro.reg[8] == 0xC7);
    for (unsigned k = 0; k < 3; ++k) {
        if (k == 0) failing_read = 8;
        if (k == 1) dropped_reg = 8;
        if (k == 2) failing_reg = 8;
        assert(dps368_set_sleep(d, true) != ESP_OK);
        assert(dps368_set_sleep(d, false) == ESP_OK && (baro.reg[8] & 7) == 7);
    }
    assert(dps368_set_sleep(d, true) == ESP_OK); dropped_reg = 8;
    assert(dps368_set_sleep(d, false) == ESP_ERR_INVALID_RESPONSE);
    assert(dps368_read(d, &ds) == ESP_ERR_INVALID_STATE);
    assert(dps368_set_sleep(d, false) == ESP_OK);
    assert(!writes[1][6] || baro.reg[6] == 0x23); /* Sleep never changes calibration/precision. */
    assert(qmi8658a_set_sleep(NULL, true) == ESP_ERR_INVALID_ARG);
    assert(dps368_set_sleep(NULL, true) == ESP_ERR_INVALID_ARG);
    assert(qmi8658a_del(q) == ESP_OK && dps368_del(d) == ESP_OK);
    puts("PASS real DPS standby/restore masks only MEAS_CTRL and retains recoverability after every failure class");
    test_barometer_profiles();
    test_barometer_polynomial();
    test_gyro_calibration();
    test_large_gyro_bias();
    test_ac101s_gravity_magnitude();
    test_manual_gyro_zero();
    test_fresh_imu_burst();
    test_rpu_standby_contract();
#if CONFIG_AETHER_QMI_SHUTDOWN_RPU_TEST
    test_rpu_power_off_and_restart();
    test_rpu_power_off_failures();
#endif
    return 0;
}
