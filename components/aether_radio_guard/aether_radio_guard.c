#include "aether_radio_guard.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>

/* No allocation before the Bluetooth heap check. Both radio owners are tasks
 * at the same priority. Bound the wait within the peer radio's 1.5 s lease
 * acquisition budget and let the other task run between attempts. */
static atomic_flag s_starting = ATOMIC_FLAG_INIT;

bool aether_radio_begin_startup(void)
{
    const int64_t deadline = esp_timer_get_time() + 1000000;
    do {
        if (!atomic_flag_test_and_set_explicit(&s_starting, memory_order_acquire)) return true;
        vTaskDelay(1);
    } while (esp_timer_get_time() < deadline);
    return false;
}

void aether_radio_end_startup(void)
{
    atomic_flag_clear_explicit(&s_starting, memory_order_release);
}
