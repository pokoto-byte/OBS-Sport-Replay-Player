#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void replay_buffer_detector_start(void);
void replay_buffer_detector_stop(void);
bool replay_buffer_detector_copy_latest_path(char *buffer, size_t capacity);

#ifdef __cplusplus
}
#endif
