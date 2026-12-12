#pragma once
#include "app_io.h"
#include <string.h>
static inline bool aether_media_fs_path_ready(aether_storage_handle_t tf, const char *path)
{ return path && !strncmp(path,"/sdcard",7) && aether_storage_is_mounted(tf); }
extern uint32_t recorder_media_generation;
static inline uint32_t aether_media_fs_generation(aether_storage_handle_t tf, const char *path)
{ return aether_media_fs_path_ready(tf, path) ? recorder_media_generation : 0; }
