#include <obs-module.h>
#include <string.h>
#include "replay-frame-worker.h"
#include "replay-buffer-detector.h"

OBS_DECLARE_MODULE()

struct replay_player {
	void *worker;
	bool auto_play_latest;
	bool loop_playback;
	bool clear_at_eof;
	bool close_when_inactive;
	int fixed_speed;
	char *manual_path;
	obs_hotkey_id speed_up;
	obs_hotkey_id speed_down;
	obs_hotkey_id pause_resume;
	obs_hotkey_id restart;
};

static const char *auto_play_latest_key = "auto_play_latest_replay";
static const char *loop_playback_key = "loop_playback";
static const char *clear_at_eof_key = "clear_at_eof";
static const char *close_when_inactive_key = "close_when_inactive";
static const char *fixed_speed_key = "fixed_speed_percent";

static const char *replay_player_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "OBS Sport Replay Player";
}

static void speed_up_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_change_speed(((struct replay_player *)data)->worker, 10);
}

static void speed_down_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_change_speed(((struct replay_player *)data)->worker, -10);
}

static void pause_resume_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_toggle_pause(((struct replay_player *)data)->worker);
}

static void restart_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_restart(((struct replay_player *)data)->worker);
}

static void replay_player_update(void *data, obs_data_t *settings)
{
	struct replay_player *player = data;
	const bool was_auto_play_latest = player->auto_play_latest;
	const char *path = obs_data_get_string(settings, "file");
	player->auto_play_latest = obs_data_get_bool(settings, auto_play_latest_key);
	player->loop_playback = obs_data_get_bool(settings, loop_playback_key);
	player->clear_at_eof = obs_data_get_bool(settings, clear_at_eof_key);
	player->close_when_inactive = obs_data_get_bool(settings, close_when_inactive_key);
	int fixed_speed = (int)obs_data_get_int(settings, fixed_speed_key);
	if (fixed_speed < 20)
		fixed_speed = 20;
	else if (fixed_speed > 100)
		fixed_speed = 100;
	obs_data_set_int(settings, fixed_speed_key, fixed_speed);
	const bool fixed_speed_changed = player->fixed_speed != fixed_speed;
	player->fixed_speed = fixed_speed;
	if (player->auto_play_latest) {
		if (!obs_data_has_user_value(settings, close_when_inactive_key))
			player->close_when_inactive = true;
	}
	replay_frame_worker_configure(player->worker, player->loop_playback, player->clear_at_eof);
	if (fixed_speed_changed)
		replay_frame_worker_set_speed(player->worker, player->fixed_speed);
	if (!player->auto_play_latest) {
		const char *next_path = path ? path : "";
		const bool path_changed = !player->manual_path || strcmp(player->manual_path, next_path) != 0;
		if (path_changed || was_auto_play_latest) {
			char *copy = bstrdup(next_path);
			bfree(player->manual_path);
			player->manual_path = copy;
			replay_frame_worker_update(player->worker, player->manual_path);
		}
	} else if (!was_auto_play_latest) {
		replay_frame_worker_update(player->worker, "");
	}
}

static void replay_player_activate(void *data)
{
	struct replay_player *player = data;
	char path[32768] = {0};

	if (player->auto_play_latest) {
		if (replay_buffer_detector_copy_latest_path(path, sizeof(path)))
			replay_frame_worker_update(player->worker, path);
		else
			replay_frame_worker_update(player->worker, "");
	} else {
		replay_frame_worker_update(player->worker, player->manual_path ? player->manual_path : "");
	}
}

static void replay_player_deactivate(void *data)
{
	struct replay_player *player = data;
	if (player->auto_play_latest || player->close_when_inactive)
		replay_frame_worker_update(player->worker, "");
}

static void *replay_player_create(obs_data_t *settings, obs_source_t *source)
{
	struct replay_player *player = bzalloc(sizeof(*player));
	player->worker = replay_frame_worker_create(source);
	if (!player->worker) {
		bfree(player);
		return NULL;
	}
	player->speed_up = obs_hotkey_register_source(source, "PokotoReplayPlayer.SpeedUp", "Speed Up",
							 speed_up_hotkey, player);
	player->speed_down = obs_hotkey_register_source(source, "PokotoReplayPlayer.SpeedDown", "Speed Down",
							   speed_down_hotkey, player);
	player->pause_resume = obs_hotkey_register_source(source, "PokotoReplayPlayer.PauseResume", "Pause/Resume",
								pause_resume_hotkey, player);
	player->restart = obs_hotkey_register_source(source, "PokotoReplayPlayer.Restart", "Restart Replay",
							 restart_hotkey, player);
	if (player->speed_up == OBS_INVALID_HOTKEY_ID || player->speed_down == OBS_INVALID_HOTKEY_ID ||
		player->pause_resume == OBS_INVALID_HOTKEY_ID || player->restart == OBS_INVALID_HOTKEY_ID)
		blog(LOG_WARNING, "[OBS Sport Replay Player] Could not register one or more source hotkeys");
	replay_player_update(player, settings);
	return player;
}

static void replay_player_destroy(void *data)
{
	struct replay_player *player = data;
	obs_hotkey_unregister(player->speed_up);
	obs_hotkey_unregister(player->speed_down);
	obs_hotkey_unregister(player->pause_resume);
	obs_hotkey_unregister(player->restart);
	replay_frame_worker_destroy(player->worker);
	bfree(player->manual_path);
	bfree(player);
}

static obs_properties_t *replay_player_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *properties = obs_properties_create();
	obs_properties_add_path(properties, "file", "MP4 file", OBS_PATH_FILE, "MP4 files (*.mp4);;All files (*.*)", NULL);
	obs_properties_add_bool(properties, auto_play_latest_key, "Auto-play latest replay");
	obs_properties_add_bool(properties, loop_playback_key, "Loop playback");
	obs_properties_add_bool(properties, clear_at_eof_key, "Clear video when playback ends");
	obs_properties_add_bool(properties, close_when_inactive_key, "Close media when source becomes inactive");
	obs_properties_add_int_slider(properties, fixed_speed_key, "Fixed Speed (%)", 20, 100, 5);
	return properties;
}

static void replay_player_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, auto_play_latest_key, false);
	obs_data_set_default_bool(settings, loop_playback_key, false);
	obs_data_set_default_bool(settings, clear_at_eof_key, true);
	obs_data_set_default_bool(settings, close_when_inactive_key, false);
	obs_data_set_default_int(settings, fixed_speed_key, 100);
}

bool obs_module_load(void)
{
	replay_buffer_detector_start();
	struct obs_source_info info = {0};
	info.id = "obs_sport_replay_player";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = replay_player_get_name;
	info.create = replay_player_create;
	info.destroy = replay_player_destroy;
	info.update = replay_player_update;
	info.get_defaults = replay_player_defaults;
	info.activate = replay_player_activate;
	info.deactivate = replay_player_deactivate;
	info.get_properties = replay_player_properties;
	obs_register_source(&info);
	return true;
}

void obs_module_unload(void)
{
	replay_buffer_detector_stop();
}
