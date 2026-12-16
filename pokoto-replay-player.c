#include <obs-module.h>

OBS_DECLARE_MODULE()

static const char *replay_player_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "Pokoto Replay Player";
}

static void *replay_player_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	return source;
}

static void replay_player_destroy(void *data)
{
	/* The source pointer is borrowed from OBS; there is no private state. */
	UNUSED_PARAMETER(data);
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
	obs_register_source(&info);
	return true;
}
