#include <obs-module.h>
#include "replay-frame-worker.h"

OBS_DECLARE_MODULE()

static const char *replay_player_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "Pokoto Replay Player";
}

static void replay_player_update(void *data, obs_data_t *settings)
{
	replay_frame_worker_update(data, obs_data_get_string(settings, "file"));
}

static void *replay_player_create(obs_data_t *settings, obs_source_t *source)
{
	void *worker = replay_frame_worker_create(source);
	if (worker)
		replay_player_update(worker, settings);
	return worker;
}

static void replay_player_destroy(void *data)
{
	replay_frame_worker_destroy(data);
}

static obs_properties_t *replay_player_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *properties = obs_properties_create();
	obs_properties_add_path(properties, "file", "MP4 file", OBS_PATH_FILE, "MP4 files (*.mp4);;All files (*.*)", NULL);
	return properties;
}

bool obs_module_load(void)
{
	struct obs_source_info info = {0};
	info.id = "pokoto_replay_player";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO;
	info.get_name = replay_player_get_name;
	info.create = replay_player_create;
	info.destroy = replay_player_destroy;
	info.update = replay_player_update;
	info.get_properties = replay_player_properties;
	obs_register_source(&info);
	return true;
}
