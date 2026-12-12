#include "ac101s_audio.h"
#include "ac101s_codec.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "ac101s_audio";
static const char alert_owner;

enum {
    AUDIO_DMA_FRAMES = 240,
    PCM16_STEREO_BYTES = 4,
    ALERT_MAX_FRAMES = 5760,
    PLAYBACK_GAIN_ONE_Q15 = 1 << 15,
    PLAYBACK_GAIN_RAMP_FRAMES = 512,
    MIC_GAIN_UNITY_Q12 = 1 << 12,
    MIC_GAIN_QUIET_Q12 = 2 * MIC_GAIN_UNITY_Q12,
    MIC_CAPTURE_PEAK = 24000,
    MIC_GAIN_RELEASE_SHIFT = 12,
    MIC_GAIN_HISTORY_BITS = 8,
    RECORDING_GAIN_IDLE_Q12 = 5 * MIC_GAIN_UNITY_Q12 / 4,
    RECORDING_GAIN_MAX_Q12 = 6 * MIC_GAIN_UNITY_Q12,
    RECORDING_GAIN_MIN_Q12 = MIC_GAIN_UNITY_Q12 / 2,
    RECORDING_NOISE_LEVEL = 96,
    RECORDING_VOICE_LEVEL = 256,
    RECORDING_TARGET_LEVEL = 4800,
    RECORDING_LIMITER_KNEE = 16000,
    RECORDING_GAIN_INTERVAL = 120,
};

typedef struct {
    int32_t dc_q8;
    int32_t level_q8;
    int32_t gain_history;
    int32_t target_gain;
    unsigned gain_countdown;
} recording_gain_t;

typedef struct {
    int32_t current, target, step;
    unsigned remaining;
} playback_gain_t;

struct ac101s_audio_dev_t {
    i2s_chan_handle_t tx;
    i2s_chan_handle_t rx;
    bool tx_enabled, rx_enabled;
    i2c_master_dev_handle_t codec;
    gpio_num_t pa_enable;
    uint32_t sample_rate_hz;
    bool started;
    bool local_ready;
    bool alert_cleanup_pending;
    bool external_started;
    bool external_ready;
    bool capture_active;
    bool capture_ready;
    bool capture_external;
    const void *board_owner;
    bool board_ready;
    atomic_uint master_volume;
    int requested_volume;
    playback_gain_t playback_gain;
    unsigned speaker_silent_frames, speaker_ring_frames;
    bool speaker_enabled;
    float mic_gain_db;
    int32_t capture_gain_history;
    recording_gain_t recording_gain;
    ac101s_audio_output_t output;
    ac101s_audio_sink_t sink;
    ac101s_audio_sink_t usb_sink;
    ac101s_audio_source_t usb_source;
    ac101s_audio_input_t input;
    SemaphoreHandle_t mutex;
    atomic_uint route_epoch, stop_serial, stop_completed;
    portMUX_TYPE route_lock;
    ac101s_audio_write_metrics_t write_metrics;
#if AETHER_AUDIO_DIAG
    atomic_uint tx_queue_overflows;
#endif
    esp_err_t (*route_cancel)(void *);
    void *route_cancel_context;
};

#if AETHER_AUDIO_DIAG
static bool count_tx_queue_overflow(i2s_chan_handle_t tx, i2s_event_data_t *event, void *context)
{
    (void)tx;
    (void)event;
    ac101s_audio_handle_t handle = context;
    atomic_fetch_add_explicit(&handle->tx_queue_overflows, 1, memory_order_relaxed);
    return false;
}

uint32_t ac101s_audio_diag_tx_overflows(ac101s_audio_handle_t handle)
{
    return atomic_load_explicit(&handle->tx_queue_overflows, memory_order_relaxed);
}
#endif

/* Normal I/O keeps its 1s bound. Only contention with a route handover gets
 * enough time for the transport's bounded (3s) media-start handshake. */
static bool take_io_mutex(ac101s_audio_handle_t handle)
{
    const unsigned epoch = atomic_load(&handle->route_epoch);
    const TickType_t began = xTaskGetTickCount();
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) == pdTRUE) return true;
    const unsigned after = atomic_load(&handle->route_epoch);
    if (!(after & 1U) && after == epoch) return false;
    const TickType_t elapsed = xTaskGetTickCount() - began;
    const TickType_t budget = pdMS_TO_TICKS(4500);
    return elapsed < budget && xSemaphoreTake(handle->mutex, budget - elapsed) == pdTRUE;
}

static esp_err_t ensure_clocks(ac101s_audio_handle_t handle)
{
    if (!handle->tx_enabled) {
        const esp_err_t error = i2s_channel_enable(handle->tx);
        if (error != ESP_OK) return error;
        handle->tx_enabled = true;
    }
    if (!handle->rx_enabled) {
        const esp_err_t error = i2s_channel_enable(handle->rx);
        if (error != ESP_OK) return error;
        handle->rx_enabled = true;
    }
    return ESP_OK;
}

esp_err_t ac101s_audio_idle_clocks(ac101s_audio_handle_t handle)
{
    if (!handle) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, 0) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t error = ESP_ERR_INVALID_STATE;
    if (!handle->board_owner && (!handle->started || handle->external_started) &&
        (!handle->capture_active || handle->capture_external)) {
        error = ESP_OK;
        if (handle->rx_enabled) {
            error = i2s_channel_disable(handle->rx);
            if (error == ESP_OK) handle->rx_enabled = false;
        }
        if (error == ESP_OK && handle->tx_enabled) {
            error = i2s_channel_disable(handle->tx);
            if (error == ESP_OK) handle->tx_enabled = false;
        }
    }
    xSemaphoreGive(handle->mutex);
    return error;
}

esp_err_t ac101s_audio_new(const ac101s_audio_config_t *config,
                           ac101s_audio_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(config && config->i2c_bus && out_handle &&
                        GPIO_IS_VALID_OUTPUT_GPIO(config->pa_enable), ESP_ERR_INVALID_ARG,
                        TAG, "invalid argument");

    *out_handle = NULL;
    if (config->sample_rate_hz && config->sample_rate_hz != 48000) return ESP_ERR_NOT_SUPPORTED;
    ac101s_audio_handle_t handle = calloc(1, sizeof(*handle));
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_NO_MEM, TAG, "no memory");
    handle->pa_enable = config->pa_enable;
    handle->sample_rate_hz = 48000;
    atomic_init(&handle->master_volume, 100);
    handle->requested_volume = 100;
    atomic_init(&handle->route_epoch, 0);
    atomic_init(&handle->stop_serial, 0);
    atomic_init(&handle->stop_completed, 0);
    handle->route_lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    handle->mutex = xSemaphoreCreateMutex();
    if (!handle->mutex) {
        free(handle);
        return ESP_ERR_NO_MEM;
    }

    const gpio_config_t pa_cfg = {
        .pin_bit_mask = 1ULL << config->pa_enable,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t ret = config->pa_output_ready ? ESP_OK : gpio_config(&pa_cfg);
    if (ret != ESP_OK) {
        vSemaphoreDelete(handle->mutex);
        free(handle);
        return ret;
    }
    ESP_GOTO_ON_ERROR(gpio_set_level(config->pa_enable, 0), fail, TAG, "disable PA");

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.dma_frame_num = AUDIO_DMA_FRAMES;
    handle->speaker_ring_frames = chan_cfg.dma_desc_num * chan_cfg.dma_frame_num;
    chan_cfg.auto_clear = true;
    ESP_GOTO_ON_ERROR(i2s_new_channel(&chan_cfg, &handle->tx, &handle->rx), fail,
                      TAG, "create I2S channels");

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(handle->sample_rate_hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = config->mclk,
            .bclk = config->bclk,
            .ws = config->ws,
            .dout = config->dout,
            .din = config->din,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(handle->tx, &std_cfg), fail,
                      TAG, "initialize I2S TX");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(handle->rx, &std_cfg), fail,
                      TAG, "initialize I2S RX");
#if AETHER_AUDIO_DIAG
    atomic_init(&handle->tx_queue_overflows, 0);
    const i2s_event_callbacks_t callbacks = {.on_send_q_ovf = count_tx_queue_overflow};
    ESP_GOTO_ON_ERROR(i2s_channel_register_event_callback(handle->tx, &callbacks, handle), fail,
                      TAG, "monitor I2S TX queue");
#endif
    ESP_GOTO_ON_ERROR(ensure_clocks(handle), fail, TAG, "enable I2S clocks");

    ESP_GOTO_ON_ERROR(ac101s_codec_new(config->i2c_bus, &handle->codec), fail, TAG,
                      "init AC101S at I2C 0x33");
    ESP_LOGI(TAG, "AC101S path prepared at %lu Hz; PA remains disabled",
             (unsigned long)handle->sample_rate_hz);
    *out_handle = handle;
    return ESP_OK;

fail:
    ac101s_audio_del(handle);
    return ret;
}

static int speaker_volume(int requested, uint8_t master)
{
    const int logical = requested * master / 100;
    /* Round upward so a previously nonzero logical level remains audible.
     * True zero still mutes the DAC and keeps the amplifier disabled. */
    return (logical * AC101S_AUDIO_SPEAKER_VOLUME_MAX + 99) / 100;
}

static unsigned get_master_volume(ac101s_audio_handle_t handle)
{
    return atomic_load_explicit(&handle->master_volume, memory_order_relaxed);
}

static int32_t speaker_gain_q15(unsigned level)
{
    /* The AC101S line-out (datasheet Figure 2-1) changes by 3 dB per code.
     * Preserve the old speaker level at each 10% anchor and interpolate
     * between them. The lowest segment reaches actual PCM silence at zero. */
    static const uint16_t anchors[] = {
        0, 1464, 2068, 2920, 4125, 5827, 8231, 11627, 16423, 23198, PLAYBACK_GAIN_ONE_Q15,
    };
    const unsigned step = level / 1000;
    if (step == 10) return PLAYBACK_GAIN_ONE_Q15;
    const unsigned difference = anchors[step + 1] - anchors[step];
    return anchors[step] + (difference * (level % 1000) + 500) / 1000;
}

static int32_t playback_target(int volume, unsigned master, bool external)
{
    const unsigned level = (unsigned)volume * master;
    const int32_t linear = (level * PLAYBACK_GAIN_ONE_Q15 + 5000) / 10000;
    const int32_t gain = external ?
        (linear * linear + PLAYBACK_GAIN_ONE_Q15 / 2) / PLAYBACK_GAIN_ONE_Q15 : speaker_gain_q15(level);
    return gain * PLAYBACK_GAIN_RAMP_FRAMES;
}

static void reset_playback_gain(ac101s_audio_handle_t handle, int32_t target)
{
    handle->playback_gain = (playback_gain_t){.current = target, .target = target};
}

static void update_playback_target(ac101s_audio_handle_t handle, bool external)
{
    playback_gain_t *gain = &handle->playback_gain;
    const int32_t target = playback_target(handle->requested_volume, get_master_volume(handle), external);
    if (target == gain->target) return;
    gain->target = target;
    gain->step = (target - gain->current) / PLAYBACK_GAIN_RAMP_FRAMES;
    gain->remaining = PLAYBACK_GAIN_RAMP_FRAMES;
}

static void advance_playback_gain(playback_gain_t *gain, unsigned frames)
{
    if (frames >= gain->remaining) {
        gain->current = gain->target;
        gain->remaining = 0;
    } else {
        gain->current += gain->step * (int32_t)frames;
        gain->remaining -= frames;
    }
}

static const void *playback_block(const playback_gain_t *state, const void *pcm,
                                  int16_t *block, size_t bytes)
{
    if (!state->remaining) {
        if (state->current == PLAYBACK_GAIN_ONE_Q15 * PLAYBACK_GAIN_RAMP_FRAMES) {
            if ((uintptr_t)pcm % _Alignof(int16_t) == 0) return pcm;
            memcpy(block, pcm, bytes);
            return block;
        }
        if (!state->current) {
            memset(block, 0, bytes);
            return block;
        }
    }
    memcpy(block, pcm, bytes);
    playback_gain_t gain = *state;
    for (size_t i = 0; i < bytes / sizeof(*block); i += 2) {
        if (gain.remaining) advance_playback_gain(&gain, 1);
        const int32_t q15 = gain.current / PLAYBACK_GAIN_RAMP_FRAMES;
        block[i] = (int16_t)(block[i] * q15 / PLAYBACK_GAIN_ONE_Q15);
        block[i + 1] = (int16_t)(block[i + 1] * q15 / PLAYBACK_GAIN_ONE_Q15);
    }
    return block;
}

static ac101s_audio_sink_t *output_sink(ac101s_audio_handle_t handle, ac101s_audio_output_t output)
{
    return output == AC101S_OUTPUT_EXTERNAL ? &handle->sink :
           output == AC101S_OUTPUT_USB ? &handle->usb_sink : NULL;
}

static esp_err_t start_locked(ac101s_audio_handle_t handle, int volume, float mic_gain_db)
{
    if (handle->started || handle->capture_active) return ESP_ERR_INVALID_STATE;
    ESP_RETURN_ON_ERROR(gpio_set_level(handle->pa_enable, 0), TAG, "disable PA");
    handle->speaker_enabled = false;
    handle->speaker_silent_frames = 0;
    const unsigned master = get_master_volume(handle);
    ac101s_audio_sink_t *sink = handle->board_owner ? NULL : output_sink(handle, handle->output);
    if (sink) {
        if (handle->output == AC101S_OUTPUT_USB && handle->sample_rate_hz != 48000) return ESP_ERR_NOT_SUPPORTED;
        if (!sink->start || !sink->connected || !sink->connected(sink->context))
            return ESP_ERR_INVALID_STATE;
        handle->requested_volume = volume;
        handle->mic_gain_db = mic_gain_db;
        const esp_err_t error = sink->start(sink->context);
        if (error != ESP_OK) {
            /* A failed/timeout start may still own a pending USB operation.
             * A failed cleanup keeps that route owned until stop retries. */
            if (sink->stop(sink->context) != ESP_OK)
                handle->external_started = handle->started = true;
            handle->external_ready = false;
            return error;
        }
        handle->external_ready = true;
        handle->external_started = handle->started = true;
        reset_playback_gain(handle, playback_target(volume, master, true));
        ESP_LOGI(TAG, "audio start output=external stream_volume=%d master=%u", volume, master);
        return ESP_OK;
    }
    const bool alert = handle->board_owner == &alert_owner;
    const int effective = alert ? speaker_volume(volume, master) :
        (volume ? AC101S_AUDIO_SPEAKER_VOLUME_MAX : 0);
    const bool enabled = effective && master;
    esp_err_t err = ensure_clocks(handle);
    if (err != ESP_OK) return err;
    err = ac101s_codec_start(handle->codec, false, mic_gain_db);
    if (err == ESP_OK) err = ac101s_codec_set_speaker(handle->codec, effective);
    if (err == ESP_OK && enabled) err = gpio_set_level(handle->pa_enable, 1);
    if (err != ESP_OK) {
        gpio_set_level(handle->pa_enable, 0);
        handle->started = ac101s_codec_stop(handle->codec) != ESP_OK;
        return err;
    }
    handle->requested_volume = volume;
    handle->mic_gain_db = mic_gain_db;
    handle->external_started = false;
    handle->speaker_enabled = enabled;
    handle->local_ready = handle->started = true;
    reset_playback_gain(handle, playback_target(volume, master, false));
    ESP_LOGI(TAG, "audio start output=speaker stream_volume=%d master=%u codec_volume=%d PA_command=%u",
        volume, master, effective, enabled);
    return ESP_OK;
}

static esp_err_t stop_locked(ac101s_audio_handle_t handle);

static esp_err_t recover_alert_locked(ac101s_audio_handle_t handle)
{
    return handle->alert_cleanup_pending ? stop_locked(handle) : ESP_OK;
}

esp_err_t ac101s_audio_start(ac101s_audio_handle_t handle, int volume, float mic_gain_db)
{
    ESP_RETURN_ON_FALSE(handle && handle->codec, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    ESP_RETURN_ON_FALSE(volume >= 0 && volume <= 100 && isfinite(mic_gain_db) &&
                        mic_gain_db >= 0.0f && mic_gain_db <= 42.0f,
                        ESP_ERR_INVALID_ARG, TAG, "invalid volume or microphone gain");
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t error = recover_alert_locked(handle);
    if (error == ESP_OK) {
        /* A new session may acknowledge an earlier STOP only once the old
         * session is already inactive under the codec mutex. */
        if (!handle->started) atomic_store(&handle->stop_completed, atomic_load(&handle->stop_serial));
        error = handle->board_owner ? ESP_ERR_INVALID_STATE : start_locked(handle, volume, mic_gain_db);
    }
    xSemaphoreGive(handle->mutex);
    return error;
}

static esp_err_t stop_locked(ac101s_audio_handle_t handle)
{
    const esp_err_t pa_err = gpio_set_level(handle->pa_enable, 0);
    if (pa_err == ESP_OK) handle->speaker_enabled = false;
    handle->local_ready = false;
    if (!handle->started) {
        if (pa_err == ESP_OK) handle->alert_cleanup_pending = false;
        return pa_err;
    }
    if (handle->external_started) {
        ac101s_audio_sink_t *sink = output_sink(handle, handle->output);
        handle->external_ready = false;
        const esp_err_t error = sink && sink->stop ? sink->stop(sink->context) : ESP_ERR_INVALID_STATE;
        if (error == ESP_OK) handle->external_started = handle->started = false;
        return pa_err != ESP_OK ? pa_err : error;
    }
    const esp_err_t err = ac101s_codec_stop(handle->codec);
    if (err == ESP_OK) handle->started = false;
    if (err == ESP_OK && pa_err == ESP_OK) handle->alert_cleanup_pending = false;
    return pa_err != ESP_OK ? pa_err : err;
}

static esp_err_t capture_stop_locked(ac101s_audio_handle_t handle)
{
    /* An old recorder cleanup must not mute/stop a newer playback session. */
    if (!handle->capture_active) return ESP_OK;
    handle->capture_ready = false;
    if (handle->capture_external) {
        const esp_err_t err = handle->usb_source.stop(handle->usb_source.context);
        if (err == ESP_OK) handle->capture_active = handle->capture_external = false;
        return err;
    }
    const esp_err_t pa_err = gpio_set_level(handle->pa_enable, 0);
    const esp_err_t err = ac101s_codec_stop(handle->codec);
    if (err == ESP_OK) handle->capture_active = false;
    return pa_err != ESP_OK ? pa_err : err;
}

static esp_err_t capture_start_locked(ac101s_audio_handle_t handle, float gain_db)
{
    if (handle->started || handle->capture_active) return ESP_ERR_INVALID_STATE;
    esp_err_t err = gpio_set_level(handle->pa_enable, 0);
    if (err != ESP_OK) return err;
    handle->capture_active = true; /* Also owns partial-open rollback. */
    if (!handle->board_owner && handle->input == AC101S_INPUT_USB) {
        if (!handle->usb_source.start || !handle->usb_source.connected ||
            !handle->usb_source.connected(handle->usb_source.context)) {
            handle->capture_active = false;
            return ESP_ERR_INVALID_STATE;
        }
        handle->capture_external = true;
        err = handle->usb_source.start(handle->usb_source.context);
        if (err != ESP_OK) capture_stop_locked(handle);
        else handle->capture_ready = true;
        return err;
    }
    err = ensure_clocks(handle);
    if (err != ESP_OK) {
        handle->capture_active = false;
        return err;
    }
    err = ac101s_codec_start(handle->codec, true, gain_db);
    if (err != ESP_OK) {
        capture_stop_locked(handle);
    } else {
        handle->capture_gain_history = MIC_GAIN_QUIET_Q12 << MIC_GAIN_HISTORY_BITS;
        handle->recording_gain = (recording_gain_t){
            .gain_history = RECORDING_GAIN_IDLE_Q12 << MIC_GAIN_HISTORY_BITS,
            .target_gain = RECORDING_GAIN_IDLE_Q12 << MIC_GAIN_HISTORY_BITS,
        };
        handle->capture_ready = true;
        ESP_LOGI(TAG, "capture start local ADC 48000Hz PCM16 stereo, gain=%.0fdB, DAC muted, PA off", gain_db);
    }
    return err;
}

esp_err_t ac101s_audio_capture_start(ac101s_audio_handle_t handle, float gain_db)
{
    if (!handle || !handle->codec || !handle->rx || !isfinite(gain_db) || gain_db < 0 || gain_db > 42)
        return ESP_ERR_INVALID_ARG;
    if (handle->sample_rate_hz != 48000) return ESP_ERR_NOT_SUPPORTED;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = recover_alert_locked(handle);
    if (err == ESP_OK)
        err = handle->board_owner ? ESP_ERR_INVALID_STATE : capture_start_locked(handle, gain_db);
    xSemaphoreGive(handle->mutex);
    return err;
}

static int32_t recording_target_gain(int32_t level)
{
    /* Keep the quiet floor low without gating faint sounds or syllables. */
    if (level <= RECORDING_NOISE_LEVEL) return RECORDING_GAIN_IDLE_Q12;
    if (level < RECORDING_VOICE_LEVEL) {
        return RECORDING_GAIN_IDLE_Q12 + (RECORDING_GAIN_MAX_Q12 - RECORDING_GAIN_IDLE_Q12) *
            (level - RECORDING_NOISE_LEVEL) / (RECORDING_VOICE_LEVEL - RECORDING_NOISE_LEVEL);
    }
    const int32_t target = RECORDING_TARGET_LEVEL * MIC_GAIN_UNITY_Q12 / level;
    if (target > RECORDING_GAIN_MAX_Q12) return RECORDING_GAIN_MAX_Q12;
    if (target < RECORDING_GAIN_MIN_Q12) return RECORDING_GAIN_MIN_Q12;
    return target;
}

static int16_t process_recording_sample(recording_gain_t *state, int16_t sample)
{
    /* Remove DC and sub-bass from both the detector and the recorded signal. */
    const int32_t dc_delta_q8 = (int32_t)sample * 256 - state->dc_q8;
    state->dc_q8 += dc_delta_q8 / 128;
    const int32_t signal = dc_delta_q8 / 256;
    const int32_t magnitude = signal < 0 ? -signal : signal;

    /* Measure the envelope continuously, without letting one peak set the gain
     * for every frame in a read. At 48 kHz the detector rises in ~5 ms. */
    const int32_t level_delta = magnitude * 256 - state->level_q8;
    state->level_q8 += level_delta / (level_delta > 0 ? 240 : 2048);
    if (state->gain_countdown == 0) {
        state->target_gain = recording_target_gain(state->level_q8 / 256)
            << MIC_GAIN_HISTORY_BITS;
        state->gain_countdown = RECORDING_GAIN_INTERVAL;
    }
    --state->gain_countdown;

    const int32_t delta = state->target_gain - state->gain_history;
    state->gain_history += delta < 0 ? -((-delta + 127) / 128) : (delta + 511) / 512;
    const int32_t gain = state->gain_history >> MIC_GAIN_HISTORY_BITS;
    int32_t output = magnitude * gain / MIC_GAIN_UNITY_Q12;
    if (output > RECORDING_LIMITER_KNEE) {
        const uint32_t excess = (uint32_t)(output - RECORDING_LIMITER_KNEE);
        const uint32_t headroom = MIC_CAPTURE_PEAK - RECORDING_LIMITER_KNEE;
        /* The product fits uint32_t for the maximum DC step and 6x gain. */
        output = RECORDING_LIMITER_KNEE + headroom * excess / (headroom + excess);
    }
    return (int16_t)(signal < 0 ? -output : output);
}

static void finish_board_capture(ac101s_audio_handle_t handle, uint8_t *frames, size_t bytes)
{
    if (handle->capture_active && !handle->board_owner) {
        for (size_t i = 0; i < bytes; i += PCM16_STEREO_BYTES) {
            int16_t sample;
            memcpy(&sample, frames + i, sizeof(sample));
            sample = process_recording_sample(&handle->recording_gain, sample);
            memcpy(frames + i, &sample, sizeof(sample));
            memcpy(frames + i + sizeof(sample), &sample, sizeof(sample));
        }
        return;
    }

    const bool voice_capture = handle->capture_active;
    int32_t gain = handle->capture_gain_history;
    int32_t target = gain;
    if (voice_capture) {
        int32_t peak = 1;
        for (size_t i = 0; i < bytes; i += PCM16_STEREO_BYTES) {
            int16_t sample;
            memcpy(&sample, frames + i, sizeof(sample));
            const int32_t magnitude = sample < 0 ? -(int32_t)sample : sample;
            if (magnitude > peak) peak = magnitude;
        }
        const int32_t peak_gain = MIC_CAPTURE_PEAK * MIC_GAIN_UNITY_Q12 / peak;
        const int32_t target_q12 = peak_gain < MIC_GAIN_QUIET_Q12 ? peak_gain : MIC_GAIN_QUIET_Q12;
        target = target_q12 << MIC_GAIN_HISTORY_BITS;
        /* The full block is already buffered. Limit a sudden loud input before
         * writing any sample, and restore quiet gain over about 85 ms at 48 kHz. */
        if (gain > target) gain = target;
    }
    for (size_t i = 0; i < bytes; i += PCM16_STEREO_BYTES) {
        int16_t sample;
        memcpy(&sample, frames + i, sizeof(sample));
        if (voice_capture) {
            gain += (target - gain + (1 << MIC_GAIN_RELEASE_SHIFT) - 1) >> MIC_GAIN_RELEASE_SHIFT;
            const int32_t gain_q12 = gain >> MIC_GAIN_HISTORY_BITS;
            sample = (int16_t)((int32_t)sample * gain_q12 / MIC_GAIN_UNITY_Q12);
            memcpy(frames + i, &sample, sizeof(sample));
        }
        /* The mono ADC is in the first slot. Both caller channels use it. */
        memcpy(frames + i + sizeof(sample), &sample, sizeof(sample));
    }
    if (voice_capture) handle->capture_gain_history = gain;
}

static esp_err_t board_pcm_locked(ac101s_audio_handle_t handle, bool capture, void *data,
                                  size_t bytes, TickType_t began, TickType_t budget)
{
    const bool apply_gain = !capture && handle->board_owner != &alert_owner;
    int16_t block[AUDIO_DMA_FRAMES * 2];
    size_t offset = 0;
    while (offset < bytes) {
        const TickType_t elapsed = xTaskGetTickCount() - began;
        if (elapsed >= budget) return ESP_ERR_TIMEOUT;
        TickType_t wait = budget - elapsed;
        size_t chunk = bytes - offset;
        if (handle->board_owner) {
            /* IDF applies its timeout per DMA queue wait. One buffer's worth
             * of PCM may straddle two descriptors, so reserve half the
             * remaining time per wait. The codec mutex serializes all I/O. */
            const size_t dma_bytes = AUDIO_DMA_FRAMES * PCM16_STEREO_BYTES;
            if (chunk > dma_bytes) chunk = dma_bytes;
            wait /= 2;
        }
        void *const original = (uint8_t *)data + offset;
        const void *output = original;
        bool silent = false;
        if (apply_gain) {
            if (chunk > sizeof(block)) chunk = sizeof(block);
            update_playback_target(handle, false);
            const playback_gain_t *gain = &handle->playback_gain;
            silent = !gain->current && !gain->target;
            if (!silent) {
                handle->speaker_silent_frames = 0;
                if (!handle->speaker_enabled) {
                    const esp_err_t enabled = gpio_set_level(handle->pa_enable, 1);
                    if (enabled != ESP_OK) return enabled;
                    handle->speaker_enabled = true;
                }
            }
            output = playback_block(gain, original, block, chunk);
        }
        const uint32_t timeout_ms = wait * portTICK_PERIOD_MS;
        size_t count = 0;
        /* Preserve the actual byte count. A partial DMA read must never
         * publish unread memory as a valid capture frame. */
        const esp_err_t err = capture
            ? i2s_channel_read(handle->rx, original, chunk, &count, timeout_ms)
            : i2s_channel_write(handle->tx, output, chunk, &count, timeout_ms);
        if (err != ESP_OK) return err;
        if (!count || count > chunk || count % PCM16_STEREO_BYTES) return ESP_FAIL;
        if (apply_gain) {
            const unsigned frames = count / PCM16_STEREO_BYTES;
            advance_playback_gain(&handle->playback_gain, frames);
            /* Let queued ramp samples reach the speaker before turning the
             * amp off. A full ring of accepted silent frames displaces them. */
            if (silent && handle->speaker_enabled) {
                handle->speaker_silent_frames += frames;
                if (handle->speaker_silent_frames >= handle->speaker_ring_frames &&
                    !get_master_volume(handle)) {
                    const esp_err_t disabled = gpio_set_level(handle->pa_enable, 0);
                    if (disabled != ESP_OK) return disabled;
                    handle->speaker_enabled = false;
                }
            }
        }
        offset += count;
    }
    if (capture) finish_board_capture(handle, data, bytes);
    return ESP_OK;
}

esp_err_t ac101s_audio_play_alert(ac101s_audio_handle_t handle, const int16_t *pcm, size_t frames)
{
    if (!handle || !handle->codec || !handle->tx || !pcm || !frames || frames > ALERT_MAX_FRAMES)
        return ESP_ERR_INVALID_ARG;
    if (handle->sample_rate_hz != 48000) return ESP_ERR_NOT_SUPPORTED;
    if (xSemaphoreTake(handle->mutex, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;

    esp_err_t error = recover_alert_locked(handle);
    if (error == ESP_OK && (handle->started || handle->capture_active || handle->board_owner ||
        atomic_load(&handle->stop_serial) != atomic_load(&handle->stop_completed)))
        error = ESP_ERR_INVALID_STATE;
    if (error == ESP_OK && get_master_volume(handle)) {
        const int previous_volume = handle->requested_volume;
        const float previous_gain = handle->mic_gain_db;
        /* The local-only owner token keeps a configured USB/BT sink untouched.
         * Holding the mutex over the burst makes ordinary starts serialize
         * behind it instead of mistaking it for an active media session. */
        handle->board_owner = &alert_owner;
        error = start_locked(handle, 85, 24.0f);
        if (error == ESP_OK) {
            const size_t bytes = frames * PCM16_STEREO_BYTES;
            error = board_pcm_locked(handle, false, (void *)pcm, bytes,
                                     xTaskGetTickCount(), pdMS_TO_TICKS(200));
            /* An accepted write still leaves up to one I2S DMA ring queued. */
            if (error == ESP_OK) vTaskDelay(pdMS_TO_TICKS(40));
        }
        const esp_err_t stopped = stop_locked(handle);
        handle->alert_cleanup_pending = stopped != ESP_OK;
        if (error == ESP_OK) error = stopped;
        handle->board_owner = NULL;
        handle->requested_volume = previous_volume;
        handle->mic_gain_db = previous_gain;
    }
    xSemaphoreGive(handle->mutex);
    return error;
}

esp_err_t ac101s_audio_capture_read(ac101s_audio_handle_t handle, void *data, size_t bytes)
{
    if (!handle || !data || !bytes || bytes > INT_MAX || bytes % 4U) return ESP_ERR_INVALID_ARG;
    const TickType_t began = xTaskGetTickCount(), budget = pdMS_TO_TICKS(1000);
    if (xSemaphoreTake(handle->mutex, budget) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (handle->board_owner || !handle->capture_active || !handle->capture_ready) goto done;
    if (handle->capture_external) {
        const TickType_t elapsed = xTaskGetTickCount() - began;
        if (elapsed >= budget) err = ESP_ERR_TIMEOUT;
        else if (!handle->usb_source.connected(handle->usb_source.context)) err = ESP_ERR_INVALID_STATE;
        else err = handle->usb_source.read(handle->usb_source.context, data, bytes,
                                           (budget - elapsed) * portTICK_PERIOD_MS);
        goto done;
    }
    err = board_pcm_locked(handle, true, data, bytes, began, budget);
done:
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_capture_stop(ac101s_audio_handle_t handle)
{
    if (!handle) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t err = handle->board_owner ? ESP_OK : capture_stop_locked(handle);
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_board_start(ac101s_audio_handle_t handle, const void *owner,
                                  bool capture, int volume, float gain_db)
{
    if (!handle || !owner || !handle->codec || !handle->rx || !handle->tx ||
        volume < 0 || volume > 100 || !isfinite(gain_db) || gain_db < 0 || gain_db > 42)
        return ESP_ERR_INVALID_ARG;
    if (handle->sample_rate_hz != 48000) return ESP_ERR_NOT_SUPPORTED;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(60)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = recover_alert_locked(handle);
    if (err == ESP_OK && !handle->board_owner && !handle->capture_active && !handle->started) {
        handle->board_owner = owner;
        err = capture ? capture_start_locked(handle, gain_db) : start_locked(handle, volume, gain_db);
        handle->board_ready = err == ESP_OK;
        if (!handle->capture_active && !handle->started) handle->board_owner = NULL;
    } else if (err == ESP_OK) err = ESP_ERR_INVALID_STATE;
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_board_pcm(ac101s_audio_handle_t handle, const void *owner,
                                void *data, size_t bytes, uint32_t timeout_ms)
{
    if (!handle || !owner || !data || !bytes || bytes > INT_MAX || bytes % 4U ||
        !timeout_ms || timeout_ms > 1000) return ESP_ERR_INVALID_ARG;
    const TickType_t began = xTaskGetTickCount();
    const TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    const TickType_t budget = ticks ? ticks : 1;
    if (xSemaphoreTake(handle->mutex, budget) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (handle->board_owner == owner && handle->board_ready)
        err = board_pcm_locked(handle, handle->capture_active, data, bytes, began, budget);
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_board_stop(ac101s_audio_handle_t handle, const void *owner)
{
    if (!handle || !owner) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(60)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_OK;
    if (handle->board_owner == owner) {
        handle->board_ready = false;
        err = handle->capture_active ? capture_stop_locked(handle) : stop_locked(handle);
        if (!handle->capture_active && !handle->started) handle->board_owner = NULL;
    }
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_stop(ac101s_audio_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    atomic_fetch_add(&handle->stop_serial, 1);
    /* A transport start may hold mutex while awaiting an ACK. Its stop is a
     * cancellation signal and must not wait behind that very handshake. */
    portENTER_CRITICAL(&handle->route_lock);
    esp_err_t (*cancel)(void *) = handle->route_cancel;
    void *context = handle->route_cancel_context;
    portEXIT_CRITICAL(&handle->route_lock);
    if (cancel) cancel(context);
    const TickType_t began = xTaskGetTickCount(), budget = pdMS_TO_TICKS(1000);
    for (;;) {
        if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(10)) == pdTRUE) break;
        if ((TickType_t)(xTaskGetTickCount() - began) >= budget) return ESP_ERR_TIMEOUT;
        portENTER_CRITICAL(&handle->route_lock);
        cancel = handle->route_cancel; context = handle->route_cancel_context;
        portEXIT_CRITICAL(&handle->route_lock);
        /* Recheck even if the first snapshot was NULL: a competing route may
         * have acquired mutex and published its handshake after that point. */
        if (cancel) cancel(context);
    }
    const unsigned requested_stop = atomic_load(&handle->stop_serial);
    const esp_err_t err = handle->board_owner ? ESP_OK : stop_locked(handle);
    if (err == ESP_OK) atomic_store(&handle->stop_completed, requested_stop);
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_del(ac101s_audio_handle_t handle)
{
    if (!handle) {
        return ESP_OK;
    }
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t capture_error = capture_stop_locked(handle);
    if (capture_error != ESP_OK) {
        xSemaphoreGive(handle->mutex);
        return capture_error;
    }
    const esp_err_t playback_error = stop_locked(handle);
    if (playback_error != ESP_OK) {
        xSemaphoreGive(handle->mutex);
        return playback_error;
    }
    if (handle->codec) {
        const esp_err_t err = i2c_master_bus_rm_device(handle->codec);
        if (err != ESP_OK) {
            xSemaphoreGive(handle->mutex);
            return err;
        }
    }
    if (handle->tx) {
        if (handle->tx_enabled) i2s_channel_disable(handle->tx);
        i2s_del_channel(handle->tx);
    }
    if (handle->rx) {
        if (handle->rx_enabled) i2s_channel_disable(handle->rx);
        i2s_del_channel(handle->rx);
    }
    gpio_set_level(handle->pa_enable, 0);
    gpio_reset_pin(handle->pa_enable);
    xSemaphoreGive(handle->mutex);
    vSemaphoreDelete(handle->mutex);
    free(handle);
    return ESP_OK;
}

static uint32_t write_elapsed_us(int64_t began)
{
    const int64_t elapsed = esp_timer_get_time() - began;
    return elapsed <= 0 ? 0 : elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
}

static void record_write(ac101s_audio_handle_t handle, uint32_t mutex_us,
                         uint32_t output_us, bool acquired, esp_err_t error)
{
    portENTER_CRITICAL(&handle->route_lock);
    ac101s_audio_write_metrics_t *m = &handle->write_metrics;
    ++m->write_calls;
    m->mutex_wait_us = mutex_us;
    if (mutex_us > m->mutex_wait_max_us) m->mutex_wait_max_us = mutex_us;
    m->output_write_us = output_us;
    if (output_us > m->output_write_max_us) m->output_write_max_us = output_us;
    if (!acquired) ++m->mutex_timeouts;
    else if (error != ESP_OK) ++m->output_errors;
    m->last_error = error;
    portEXIT_CRITICAL(&handle->route_lock);
}

esp_err_t ac101s_audio_get_write_metrics(ac101s_audio_handle_t handle,
                                        ac101s_audio_write_metrics_t *out)
{
    if (!handle || !out) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&handle->route_lock);
    *out = handle->write_metrics;
    portEXIT_CRITICAL(&handle->route_lock);
    return ESP_OK;
}

esp_err_t ac101s_audio_write(ac101s_audio_handle_t handle, void *data, size_t bytes)
{
    ESP_RETURN_ON_FALSE(handle && data && bytes && bytes <= INT_MAX && !(bytes % 4U),
                        ESP_ERR_INVALID_ARG, TAG, "invalid stereo PCM buffer");
    const int64_t mutex_begin = esp_timer_get_time();
    const bool acquired = take_io_mutex(handle);
    const uint32_t mutex_us = write_elapsed_us(mutex_begin);
    if (!acquired) {
        record_write(handle, mutex_us, 0, false, ESP_ERR_TIMEOUT);
        return ESP_ERR_TIMEOUT;
    }
    const int64_t output_begin = esp_timer_get_time();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!handle->board_owner && handle->started && handle->external_started && handle->external_ready) {
        ac101s_audio_sink_t *sink = output_sink(handle, handle->output);
        int16_t block[256 * 2];
        const TickType_t started = xTaskGetTickCount();
        err = ESP_OK;
        for (size_t offset = 0; offset < bytes;) {
            if (!sink->connected(sink->context)) err = ESP_ERR_INVALID_STATE;
            else err = ESP_OK;
            const uint64_t elapsed = (uint64_t)(TickType_t)(xTaskGetTickCount() - started) * portTICK_PERIOD_MS;
            if (elapsed >= 1000) { err = ESP_ERR_TIMEOUT; break; }
            size_t amount = bytes - offset;
            if (amount > sizeof(block)) amount = sizeof(block);
            if (err == ESP_OK) {
                update_playback_target(handle, true);
                const void *output = playback_block(&handle->playback_gain,
                    (const uint8_t *)data + offset, block, amount);
                err = sink->write(sink->context, output, amount, 1000 - (uint32_t)elapsed);
            }
            if (err != ESP_OK && handle->output == AC101S_OUTPUT_USB && !sink->connected(sink->context)) {
                /* USB removal is a route change, not a decoder failure. Keep
                 * the current media session and feed its remaining original
                 * PCM through the capped local speaker path immediately. */
                err = stop_locked(handle);
                if (err == ESP_OK) {
                    handle->output = AC101S_OUTPUT_SPEAKER;
                    /* A waiting media STOP can publish while USB cleanup is
                     * pending under this mutex. Removal must not resurrect
                     * that stopped stream on the speaker. */
                    if (atomic_load(&handle->stop_serial) != atomic_load(&handle->stop_completed))
                        err = ESP_ERR_INVALID_STATE;
                    else err = start_locked(handle, handle->requested_volume, handle->mic_gain_db);
                    if (err == ESP_OK && atomic_load(&handle->stop_serial) != atomic_load(&handle->stop_completed)) {
                        const esp_err_t stopped = stop_locked(handle);
                        err = stopped == ESP_OK ? ESP_ERR_INVALID_STATE : stopped;
                    }
                }
                if (err == ESP_OK)
                    err = board_pcm_locked(handle, false, (uint8_t *)data + offset, bytes - offset,
                                           xTaskGetTickCount(), pdMS_TO_TICKS(1000));
                break;
            }
            if (err != ESP_OK) break;
            advance_playback_gain(&handle->playback_gain, amount / PCM16_STEREO_BYTES);
            offset += amount;
        }
    } else if (!handle->board_owner && handle->local_ready) {
        err = board_pcm_locked(handle, false, data, bytes, xTaskGetTickCount(), pdMS_TO_TICKS(1000));
    }
    const uint32_t output_us = write_elapsed_us(output_begin);
    record_write(handle, mutex_us, output_us, true, err);
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_read(ac101s_audio_handle_t handle, void *data, size_t bytes)
{
    ESP_RETURN_ON_FALSE(handle && data && bytes && bytes <= INT_MAX && !(bytes % 4U),
                        ESP_ERR_INVALID_ARG, TAG, "invalid stereo PCM buffer");
    if (!take_io_mutex(handle)) return ESP_ERR_TIMEOUT;
    const esp_err_t err = handle->board_owner ? ESP_ERR_INVALID_STATE :
        handle->external_started ? ESP_ERR_NOT_SUPPORTED : handle->local_ready
        ? board_pcm_locked(handle, true, data, bytes, xTaskGetTickCount(), pdMS_TO_TICKS(1000))
        : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_set_master_volume(ac101s_audio_handle_t handle, uint8_t volume)
{
    if (!handle || volume > 100) return ESP_ERR_INVALID_ARG;
    atomic_store_explicit(&handle->master_volume, volume, memory_order_relaxed);
    return ESP_OK;
}

esp_err_t ac101s_audio_get_master_volume(ac101s_audio_handle_t handle, uint8_t *volume)
{
    if (!handle || !volume) return ESP_ERR_INVALID_ARG;
    *volume = get_master_volume(handle);
    return ESP_OK;
}

esp_err_t ac101s_audio_set_external_sink(ac101s_audio_handle_t handle, const ac101s_audio_sink_t *sink)
{
    if (!handle || (sink && (!sink->start || !sink->stop || !sink->write || !sink->connected)))
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t error = handle->started || handle->capture_active ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (error == ESP_OK) {
        handle->sink = sink ? *sink : (ac101s_audio_sink_t){0};
        if (!sink && handle->output == AC101S_OUTPUT_EXTERNAL) handle->output = AC101S_OUTPUT_SPEAKER;
    }
    xSemaphoreGive(handle->mutex);
    return error;
}

esp_err_t ac101s_audio_set_usb_sink(ac101s_audio_handle_t handle, const ac101s_audio_sink_t *sink)
{
    if (!handle || (sink && (!sink->start || !sink->stop || !sink->write || !sink->connected))) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t err = handle->started || handle->capture_active ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (err == ESP_OK) {
        handle->usb_sink = sink ? *sink : (ac101s_audio_sink_t){0};
        if (!sink && handle->output == AC101S_OUTPUT_USB) handle->output = AC101S_OUTPUT_SPEAKER;
    }
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_set_usb_source(ac101s_audio_handle_t handle, const ac101s_audio_source_t *source)
{
    if (!handle || (source && (!source->start || !source->stop || !source->read || !source->connected))) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t err = handle->started || handle->capture_active ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (err == ESP_OK) {
        handle->usb_source = source ? *source : (ac101s_audio_source_t){0};
        if (!source && handle->input == AC101S_INPUT_USB) handle->input = AC101S_INPUT_BOARD;
    }
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_set_input(ac101s_audio_handle_t handle, ac101s_audio_input_t input)
{
    if (!handle || (input != AC101S_INPUT_BOARD && input != AC101S_INPUT_USB)) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    esp_err_t err = ESP_OK;
    if (handle->capture_active && input != handle->input) err = ESP_ERR_INVALID_STATE;
    else if (input == AC101S_INPUT_USB && (!handle->usb_source.connected || !handle->usb_source.connected(handle->usb_source.context)))
        err = ESP_ERR_INVALID_STATE;
    else handle->input = input;
    xSemaphoreGive(handle->mutex);
    return err;
}

esp_err_t ac101s_audio_get_input(ac101s_audio_handle_t handle, ac101s_audio_input_t *input)
{
    if (!handle || !input) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    *input = handle->input;
    xSemaphoreGive(handle->mutex);
    return ESP_OK;
}

esp_err_t ac101s_audio_set_output(ac101s_audio_handle_t handle, ac101s_audio_output_t output)
{
    if (!handle || (output != AC101S_OUTPUT_SPEAKER && output != AC101S_OUTPUT_EXTERNAL && output != AC101S_OUTPUT_USB))
        return ESP_ERR_INVALID_ARG;
    const unsigned stop_serial = atomic_load(&handle->stop_serial);
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    const esp_err_t alert_recovery = recover_alert_locked(handle);
    if (alert_recovery != ESP_OK) {
        xSemaphoreGive(handle->mutex);
        return alert_recovery;
    }
    if (handle->board_owner || handle->capture_active) {
        const esp_err_t result = output == handle->output ? ESP_OK : ESP_ERR_INVALID_STATE;
        xSemaphoreGive(handle->mutex);
        return result;
    }
    const unsigned requested_stop = atomic_load(&handle->stop_serial);
    if (requested_stop != atomic_load(&handle->stop_completed)) {
        /* STOP may have published its serial before this route acquired the
         * mutex, even if this function captured the same new serial. Complete
         * that stop instead of starting/rolling back either output. */
        const esp_err_t stopped = stop_locked(handle);
        if (stopped == ESP_OK) atomic_store(&handle->stop_completed, requested_stop);
        xSemaphoreGive(handle->mutex);
        return stopped == ESP_OK ? ESP_ERR_INVALID_STATE : stopped;
    }
    if (output == handle->output) {
        const esp_err_t err = handle->external_started && !handle->external_ready ? ESP_ERR_INVALID_STATE : ESP_OK;
        xSemaphoreGive(handle->mutex); return err;
    }
    ac101s_audio_sink_t *sink = output_sink(handle, output);
    if (sink && (!sink->connected || !sink->connected(sink->context))) {
        xSemaphoreGive(handle->mutex);
        return ESP_ERR_INVALID_STATE;
    }
    const bool was_started = handle->local_ready || handle->external_ready;
    const ac101s_audio_output_t previous = handle->output;
    atomic_fetch_add(&handle->route_epoch, 1);
    portENTER_CRITICAL(&handle->route_lock);
    ac101s_audio_sink_t *cancel = sink ? sink : output_sink(handle, previous);
    handle->route_cancel = cancel ? cancel->stop : NULL;
    handle->route_cancel_context = cancel ? cancel->context : NULL;
    portEXIT_CRITICAL(&handle->route_lock);
    esp_err_t error = stop_locked(handle);
    if (error == ESP_OK) {
        handle->output = output;
        if (was_started && stop_serial == atomic_load(&handle->stop_serial))
            error = start_locked(handle, handle->requested_volume, handle->mic_gain_db);
        if (error != ESP_OK) {
            const esp_err_t cleanup = stop_locked(handle);
            if (cleanup == ESP_OK) handle->output = previous;
            /* A failed route change must not silently publish the new route. */
            if (cleanup == ESP_OK && stop_serial == atomic_load(&handle->stop_serial) &&
                start_locked(handle, handle->requested_volume, handle->mic_gain_db) != ESP_OK)
                gpio_set_level(handle->pa_enable, 0);
            if (cleanup != ESP_OK) error = cleanup;
        }
    }
    if (stop_serial != atomic_load(&handle->stop_serial)) {
        const esp_err_t stopped = stop_locked(handle);
        error = stopped == ESP_OK ? ESP_ERR_INVALID_STATE : stopped;
    }
    portENTER_CRITICAL(&handle->route_lock);
    handle->route_cancel = NULL; handle->route_cancel_context = NULL;
    portEXIT_CRITICAL(&handle->route_lock);
    atomic_fetch_add(&handle->route_epoch, 1);
    xSemaphoreGive(handle->mutex);
    return error;
}

esp_err_t ac101s_audio_get_output(ac101s_audio_handle_t handle, ac101s_audio_output_t *output)
{
    if (!handle || !output) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(handle->mutex, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    *output = handle->output;
    xSemaphoreGive(handle->mutex);
    return ESP_OK;
}
