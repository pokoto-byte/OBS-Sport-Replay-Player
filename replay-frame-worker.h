#pragma once

#include <obs.h>

#ifdef __cplusplus
extern "C" {
#endif

void *replay_frame_worker_create(obs_source_t *source);
void replay_frame_worker_update(void *worker, const char *path);
void replay_frame_worker_configure(void *worker, bool loop_playback, bool clear_at_eof);
void replay_frame_worker_set_speed(void *worker, int percent);
void replay_frame_worker_change_speed(void *worker, int delta);
void replay_frame_worker_toggle_pause(void *worker);
void replay_frame_worker_restart(void *worker);
void replay_frame_worker_destroy(void *worker);

#ifdef __cplusplus
}
#endif
