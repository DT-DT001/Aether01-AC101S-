#pragma once

#include <stdbool.h>

/* Owner tasks only. The two drivers share a limited internal DMA heap. Keep
 * their startup allocations separate, including Bluetooth's admission check.
 * No radio callback, stream or connection waits on this guard. */
bool aether_radio_begin_startup(void);
void aether_radio_end_startup(void);
