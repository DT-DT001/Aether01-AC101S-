#pragma once
#include "freertos/queue.h"
QueueHandle_t xQueueCreateWithCaps(unsigned,size_t,unsigned);
void vQueueDeleteWithCaps(QueueHandle_t);
