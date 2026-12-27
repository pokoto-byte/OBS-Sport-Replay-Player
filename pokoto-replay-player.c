#include <obs-module.h>
#include <stdio.h>
#include <string.h>
#include "osrc-external-replay.h"
#include "replay-frame-worker.h"
#include "replay-buffer-detector.h"

OBS_DECLARE_MODULE()

struct replay_player {
	obs_source_t *source;
	void *worker;
	bool auto_play_latest;
	bool loop_playback;
	bool clear_at_eof;
	bool close_when_inactive;
	int fixed_speed;
	bool dynamic_speed_enabled;
	struct replay_frame_worker_event dynamic_events[REPLAY_FRAME_WORKER_EVENT_COUNT];
	bool frame_history_enabled;
	int frame_history_memory_mb;
	char *manual_path;
	obs_hotkey_id speed_up;
	obs_hotkey_id speed_down;
	obs_hotkey_id pause_resume;
	obs_hotkey_id next_frame;
	obs_hotkey_id previous_frame;
	obs_hotkey_id jump_back_2s;
	obs_hotkey_id restart;
};

static const char *auto_play_latest_key = "auto_play_latest_replay";
static const char *loop_playback_key = "loop_playback";
static const char *clear_at_eof_key = "clear_at_eof";
static const char *close_when_inactive_key = "close_when_inactive";
static const char *fixed_speed_key = "fixed_speed_percent";
static const char *loaded_replay_key = "currently_loaded_replay";
static const char *dynamic_speed_enabled_key = "dynamic_speed_enabled";
static const char *frame_history_enabled_key = "enable_frame_history";
static const char *frame_history_memory_key = "frame_history_memory_mb";
static const char *dynamic_event_enabled_keys[REPLAY_FRAME_WORKER_EVENT_COUNT] = {
	"dynamic_event_1_enabled", "dynamic_event_2_enabled", "dynamic_event_3_enabled"};
static const char *dynamic_event_time_keys[REPLAY_FRAME_WORKER_EVENT_COUNT] = {
	"dynamic_event_1_time_seconds", "dynamic_event_2_time_seconds", "dynamic_event_3_time_seconds"};
static const char *dynamic_event_speed_keys[REPLAY_FRAME_WORKER_EVENT_COUNT] = {
	"dynamic_event_1_speed_percent", "dynamic_event_2_speed_percent", "dynamic_event_3_speed_percent"};

static const char *replay_player_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "OBS Sport Replay Player";
}

static int64_t replay_player_media_get_duration(void *data)
{
	return replay_frame_worker_media_get_duration(((struct replay_player *)data)->worker);
}

static int64_t replay_player_media_get_time(void *data)
{
	return replay_frame_worker_media_get_time(((struct replay_player *)data)->worker);
}

static enum obs_media_state replay_player_media_get_state(void *data)
{
	return replay_frame_worker_media_get_state(((struct replay_player *)data)->worker);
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

static void next_frame_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_next_frame(((struct replay_player *)data)->worker);
}

static void previous_frame_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_previous_frame(((struct replay_player *)data)->worker);
}

static void jump_back_2s_hotkey(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);
	if (pressed)
		replay_frame_worker_jump_back_2s(((struct replay_player *)data)->worker);
}

static void replay_player_update(void *data, obs_data_t *settings)
{
	struct replay_player *player = data;
	const bool was_auto_play_latest = player->auto_play_latest;
	const char *path = obs_data_get_string(settings, "file");
	player->auto_play_latest = obs_data_get_bool(settings, auto_play_latest_key);
	osrc_external_replay_update_config(player->source, player->auto_play_latest, true);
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
	player->dynamic_speed_enabled = obs_data_get_bool(settings, dynamic_speed_enabled_key);
	player->frame_history_enabled = obs_data_get_bool(settings, frame_history_enabled_key);
	player->frame_history_memory_mb = (int)obs_data_get_int(settings, frame_history_memory_key);
	if (player->frame_history_memory_mb < 32)
		player->frame_history_memory_mb = 32;
	else if (player->frame_history_memory_mb > 512)
		player->frame_history_memory_mb = 512;
	obs_data_set_int(settings, frame_history_memory_key, player->frame_history_memory_mb);
	for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i) {
		player->dynamic_events[i].enabled = obs_data_get_bool(settings, dynamic_event_enabled_keys[i]);
		player->dynamic_events[i].time_seconds = (int)obs_data_get_int(settings, dynamic_event_time_keys[i]);
		if (player->dynamic_events[i].time_seconds < 0)
			player->dynamic_events[i].time_seconds = 0;
		else if (player->dynamic_events[i].time_seconds > 3600)
			player->dynamic_events[i].time_seconds = 3600;
		obs_data_set_int(settings, dynamic_event_time_keys[i], player->dynamic_events[i].time_seconds);
		player->dynamic_events[i].speed_percent = (int)obs_data_get_int(settings, dynamic_event_speed_keys[i]);
		if (player->dynamic_events[i].speed_percent < 20)
			player->dynamic_events[i].speed_percent = 20;
		else if (player->dynamic_events[i].speed_percent > 100)
			player->dynamic_events[i].speed_percent = 100;
		obs_data_set_int(settings, dynamic_event_speed_keys[i], player->dynamic_events[i].speed_percent);
	}
	if (player->auto_play_latest) {
		if (!obs_data_has_user_value(settings, close_when_inactive_key))
			player->close_when_inactive = true;
	}
	replay_frame_worker_configure(player->worker, player->loop_playback, player->clear_at_eof,
						  player->dynamic_speed_enabled, player->dynamic_events,
						  player->frame_history_enabled, player->frame_history_memory_mb);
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
	osrc_external_replay_activate(player->source);
}

static void replay_player_deactivate(void *data)
{
	struct replay_player *player = data;
	osrc_external_replay_deactivate(player->source);
	replay_frame_worker_clear_history(player->worker);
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
	player->source = source;
	osrc_external_replay_register_source(source, player->worker);
	player->speed_up = obs_hotkey_register_source(source, "PokotoReplayPlayer.SpeedUp", "Speed Up",
							 speed_up_hotkey, player);
	player->speed_down = obs_hotkey_register_source(source, "PokotoReplayPlayer.SpeedDown", "Speed Down",
							   speed_down_hotkey, player);
	player->pause_resume = obs_hotkey_register_source(source, "PokotoReplayPlayer.PauseResume", "Pause/Resume",
								pause_resume_hotkey, player);
	player->next_frame = obs_hotkey_register_source(source, "PokotoReplayPlayer.NextFrame", "Next Frame",
								next_frame_hotkey, player);
	player->previous_frame = obs_hotkey_register_source(source, "PokotoReplayPlayer.PreviousFrame", "Previous Frame",
								previous_frame_hotkey, player);
	player->jump_back_2s = obs_hotkey_register_source(source, "PokotoReplayPlayer.JumpBack2s", "Instant Jump Backward 2s",
								jump_back_2s_hotkey, player);
	player->restart = obs_hotkey_register_source(source, "PokotoReplayPlayer.Restart", "Restart Replay",
							 restart_hotkey, player);
	if (player->speed_up == OBS_INVALID_HOTKEY_ID || player->speed_down == OBS_INVALID_HOTKEY_ID ||
		player->pause_resume == OBS_INVALID_HOTKEY_ID || player->next_frame == OBS_INVALID_HOTKEY_ID ||
		player->previous_frame == OBS_INVALID_HOTKEY_ID ||
		player->jump_back_2s == OBS_INVALID_HOTKEY_ID ||
		player->restart == OBS_INVALID_HOTKEY_ID)
		blog(LOG_WARNING, "[OBS Sport Replay Player] Could not register one or more source hotkeys");
	replay_player_update(player, settings);
	return player;
}

static void replay_player_destroy(void *data)
{
	struct replay_player *player = data;
	osrc_external_replay_unregister_source(player->source);
	obs_hotkey_unregister(player->speed_up);
	obs_hotkey_unregister(player->speed_down);
	obs_hotkey_unregister(player->pause_resume);
	obs_hotkey_unregister(player->next_frame);
	obs_hotkey_unregister(player->previous_frame);
	obs_hotkey_unregister(player->jump_back_2s);
	obs_hotkey_unregister(player->restart);
	replay_frame_worker_destroy(player->worker);
	bfree(player->manual_path);
	bfree(player);
}

static bool media_properties_modified(obs_properties_t *properties, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	UNUSED_PARAMETER(settings);
	obs_property_t *file = obs_properties_get(properties, "file");
	if (file)
		obs_property_set_enabled(file, !obs_data_get_bool(settings, auto_play_latest_key));
	return true;
}

static bool playback_speed_properties_modified(obs_properties_t *properties, obs_property_t *property,
										 obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const bool dynamic_enabled = obs_data_get_bool(settings, dynamic_speed_enabled_key);
	obs_property_t *fixed_speed = obs_properties_get(properties, fixed_speed_key);
	if (fixed_speed)
		obs_property_set_enabled(fixed_speed, !dynamic_enabled);
	for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i) {
		const bool event_enabled = dynamic_enabled &&
			obs_data_get_bool(settings, dynamic_event_enabled_keys[i]);
		obs_property_t *enabled = obs_properties_get(properties, dynamic_event_enabled_keys[i]);
		obs_property_t *time = obs_properties_get(properties, dynamic_event_time_keys[i]);
		obs_property_t *speed = obs_properties_get(properties, dynamic_event_speed_keys[i]);
		if (enabled)
			obs_property_set_enabled(enabled, dynamic_enabled);
		if (time)
			obs_property_set_enabled(time, event_enabled);
		if (speed)
			obs_property_set_enabled(speed, event_enabled);
	}
	return true;
}

static bool frame_navigation_properties_modified(obs_properties_t *properties, obs_property_t *property,
										 obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_t *memory = obs_properties_get(properties, frame_history_memory_key);
	if (memory)
		obs_property_set_enabled(memory, obs_data_get_bool(settings, frame_history_enabled_key));
	return true;
}

static obs_properties_t *replay_player_properties(void *data)
{
	obs_properties_t *properties = obs_properties_create();
	obs_properties_t *media_properties = obs_properties_create();
	obs_property_t *auto_play_latest =
		obs_properties_add_bool(media_properties, auto_play_latest_key, "Auto-play latest replay");
	obs_property_set_long_description(auto_play_latest, "Automatically loads the latest saved OBS replay.");
	char loaded_path[32768];
	const char *loaded_description = "No media loaded";
	if (data && replay_frame_worker_copy_loaded_path(((struct replay_player *)data)->worker, loaded_path,
									 sizeof(loaded_path)))
		loaded_description = loaded_path;
	obs_property_t *loaded_replay =
		obs_properties_add_text(media_properties, loaded_replay_key, "Currently loaded replay", OBS_TEXT_INFO);
	obs_property_set_long_description(loaded_replay, loaded_description);
	obs_property_text_set_info_word_wrap(loaded_replay, true);
	obs_property_t *file = obs_properties_add_path(media_properties, "file", "MP4 file", OBS_PATH_FILE,
										"MP4 files (*.mp4);;All files (*.*)", NULL);
	obs_property_set_long_description(file, "Select a video for manual playback.");
	obs_property_t *loop_playback = obs_properties_add_bool(media_properties, loop_playback_key, "Loop playback");
	obs_property_set_long_description(loop_playback, "Repeats the video when it ends.");
	obs_property_t *clear_at_eof =
		obs_properties_add_bool(media_properties, clear_at_eof_key, "Clear video when playback ends");
	obs_property_set_long_description(clear_at_eof, "Clears the video when playback ends.");
	obs_property_t *close_when_inactive =
		obs_properties_add_bool(media_properties, close_when_inactive_key, "Close media when source becomes inactive");
	obs_property_set_long_description(close_when_inactive, "Releases media resources when inactive.");
	obs_property_set_modified_callback(auto_play_latest, media_properties_modified);
	obs_properties_add_group(properties, "media_replay_section", "Media & Replay", OBS_GROUP_NORMAL,
						 media_properties);

	obs_properties_t *dynamic_properties = obs_properties_create();
	obs_property_t *fixed_speed = obs_properties_add_int_slider(dynamic_properties, fixed_speed_key,
															 "Fixed Speed (%)", 20, 100, 5);
	obs_property_set_long_description(fixed_speed, "Sets the normal playback speed (20-100%).");
	obs_property_t *dynamic_speed_enabled =
		obs_properties_add_bool(dynamic_properties, dynamic_speed_enabled_key, "Enable Dynamic Speed");
	obs_property_set_long_description(dynamic_speed_enabled, "Automatically changes speed at video timestamps.");
	for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i) {
		char label[32];
		snprintf(label, sizeof(label), "Event %zu Enabled", i + 1);
		obs_property_t *event_enabled = obs_properties_add_bool(dynamic_properties, dynamic_event_enabled_keys[i], label);
		obs_property_set_long_description(event_enabled, "Enables this scheduled speed change.");
		snprintf(label, sizeof(label), "Event %zu Time (seconds)", i + 1);
		obs_property_t *event_time =
			obs_properties_add_int(dynamic_properties, dynamic_event_time_keys[i], label, 0, 3600, 1);
		obs_property_set_long_description(event_time, "Video position in seconds.");
		snprintf(label, sizeof(label), "Event %zu Speed (%%)", i + 1);
		obs_property_t *event_speed =
			obs_properties_add_int_slider(dynamic_properties, dynamic_event_speed_keys[i], label, 20, 100, 5);
		obs_property_set_long_description(event_speed, "Playback speed applied at this position.");
	}
	obs_property_set_modified_callback(dynamic_speed_enabled, playback_speed_properties_modified);
	for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i)
		obs_property_set_modified_callback(obs_properties_get(dynamic_properties, dynamic_event_enabled_keys[i]),
											 playback_speed_properties_modified);
	obs_properties_add_group(properties, "playback_speed_section", "Playback Speed", OBS_GROUP_NORMAL,
					 dynamic_properties);

	obs_properties_t *frame_navigation_properties = obs_properties_create();
	obs_property_t *frame_history_enabled =
		obs_properties_add_bool(frame_navigation_properties, frame_history_enabled_key, "Enable Frame History");
	obs_property_set_long_description(frame_history_enabled, "Stores recent frames for backward navigation.");
	obs_property_t *frame_history_memory = obs_properties_add_int_slider(frame_navigation_properties,
												 frame_history_memory_key, "Frame History Memory (MB)", 32, 512, 1);
	obs_property_set_long_description(frame_history_memory, "Maximum RAM used for stored video frames.");
	if (data)
		obs_property_set_enabled(frame_history_memory, ((struct replay_player *)data)->frame_history_enabled);
	obs_property_set_modified_callback(frame_history_enabled, frame_navigation_properties_modified);
	obs_properties_add_group(properties, "frame_navigation_section", "Frame Navigation", OBS_GROUP_NORMAL,
					 frame_navigation_properties);
	return properties;
}

static void replay_player_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, auto_play_latest_key, false);
	obs_data_set_default_bool(settings, loop_playback_key, false);
	obs_data_set_default_bool(settings, clear_at_eof_key, true);
	obs_data_set_default_bool(settings, close_when_inactive_key, false);
	obs_data_set_default_int(settings, fixed_speed_key, 100);
	obs_data_set_default_bool(settings, dynamic_speed_enabled_key, false);
	obs_data_set_default_bool(settings, frame_history_enabled_key, true);
	obs_data_set_default_int(settings, frame_history_memory_key, 256);
	obs_data_set_default_bool(settings, dynamic_event_enabled_keys[0], true);
	obs_data_set_default_int(settings, dynamic_event_time_keys[0], 0);
	obs_data_set_default_int(settings, dynamic_event_speed_keys[0], 100);
	obs_data_set_default_bool(settings, dynamic_event_enabled_keys[1], true);
	obs_data_set_default_int(settings, dynamic_event_time_keys[1], 2);
	obs_data_set_default_int(settings, dynamic_event_speed_keys[1], 70);
	obs_data_set_default_bool(settings, dynamic_event_enabled_keys[2], true);
	obs_data_set_default_int(settings, dynamic_event_time_keys[2], 8);
	obs_data_set_default_int(settings, dynamic_event_speed_keys[2], 100);
}

bool obs_module_load(void)
{
	replay_buffer_detector_start();
	struct obs_source_info info = {0};
	info.id = "obs_sport_replay_player";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_CONTROLLABLE_MEDIA;
	info.get_name = replay_player_get_name;
	info.create = replay_player_create;
	info.destroy = replay_player_destroy;
	info.update = replay_player_update;
	info.get_defaults = replay_player_defaults;
	info.activate = replay_player_activate;
	info.deactivate = replay_player_deactivate;
	info.get_properties = replay_player_properties;
	info.media_get_duration = replay_player_media_get_duration;
	info.media_get_time = replay_player_media_get_time;
	info.media_get_state = replay_player_media_get_state;
	obs_register_source(&info);
	return true;
}

void obs_module_post_load(void)
{
	osrc_external_replay_register_vendor();
}

void obs_module_unload(void)
{
	osrc_external_replay_shutdown();
	replay_buffer_detector_stop();
}
