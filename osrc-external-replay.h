#pragma once

#include <obs.h>

#ifdef __cplusplus
extern "C" {
#endif

void osrc_external_replay_register_source(obs_source_t *source, void *worker);
void osrc_external_replay_update_config(obs_source_t *source, bool auto_play_latest, bool enabled);
bool osrc_external_replay_activate(obs_source_t *source);
void osrc_external_replay_deactivate(obs_source_t *source);
void osrc_external_replay_unregister_source(obs_source_t *source);
void osrc_external_replay_register_vendor(void);
void osrc_external_replay_shutdown(void);

#ifdef __cplusplus
}
#endif
