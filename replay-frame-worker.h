#pragma once

#include <stddef.h>
#include <obs.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REPLAY_FRAME_WORKER_EVENT_COUNT 3

struct replay_frame_worker_event {
	bool enabled;
	int time_seconds;
	int speed_percent;
};

void *replay_frame_worker_create(obs_source_t *source);
void replay_frame_worker_update(void *worker, const char *path);
void replay_frame_worker_clear_history(void *worker);
bool replay_frame_worker_copy_loaded_path(void *worker, char *buffer, size_t buffer_size);
int64_t replay_frame_worker_media_get_duration(void *worker);
int64_t replay_frame_worker_media_get_time(void *worker);
enum obs_media_state replay_frame_worker_media_get_state(void *worker);
void replay_frame_worker_configure(void *worker, bool loop_playback, bool clear_at_eof,
					   bool dynamic_speed_enabled,
					   const struct replay_frame_worker_event events[REPLAY_FRAME_WORKER_EVENT_COUNT],
					   bool frame_history_enabled, int frame_history_memory_mb);
void replay_frame_worker_set_speed(void *worker, int percent);
void replay_frame_worker_change_speed(void *worker, int delta);
void replay_frame_worker_toggle_pause(void *worker);
void replay_frame_worker_next_frame(void *worker);
void replay_frame_worker_previous_frame(void *worker);
void replay_frame_worker_jump_back_2s(void *worker);
void replay_frame_worker_restart(void *worker);
void replay_frame_worker_destroy(void *worker);

#ifdef __cplusplus
}
#endif
