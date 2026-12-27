#include "osrc-external-replay.h"

#include <obs-websocket-api.h>
#include "replay-frame-worker.h"

#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace {

constexpr char vendor_name[] = "PokotoReplayPlayer";
constexpr char request_name[] = "LoadTemporaryReplay";
constexpr char source_id[] = "obs_sport_replay_player";

struct source_entry {
	std::mutex operation_mutex;
	void *worker = nullptr;
	bool auto_play_latest = false;
	bool enabled = false;
	bool active = false;
	std::string temporary_path;
	bool temporary_path_pending = false;
};

struct integration_state {
	std::mutex sources_mutex;
	std::map<obs_source_t *, std::shared_ptr<source_entry>> sources;
	std::mutex callbacks_mutex;
	std::condition_variable callbacks_finished;
	bool shutting_down = false;
	size_t active_callbacks = 0;
	obs_websocket_vendor vendor = nullptr;
	bool request_registered = false;
};

integration_state &state()
{
	static integration_state *instance = new integration_state();
	return *instance;
}

class callback_scope {
public:
	callback_scope()
	{
		integration_state &shared = state();
		std::lock_guard lock(shared.callbacks_mutex);
		++shared.active_callbacks;
		allowed_ = !shared.shutting_down;
	}

	~callback_scope()
	{
		integration_state &shared = state();
		std::lock_guard lock(shared.callbacks_mutex);
		if (--shared.active_callbacks == 0)
			shared.callbacks_finished.notify_all();
	}

	bool allowed() const { return allowed_; }

private:
	bool allowed_ = false;
};

class source_reference {
public:
	explicit source_reference(obs_source_t *source) : source_(source) {}
	~source_reference()
	{
		if (source_)
			obs_source_release(source_);
	}
	obs_source_t *get() const { return source_; }

private:
	obs_source_t *source_;
};

void set_error(obs_data_t *response, const char *code)
{
	obs_data_set_bool(response, "success", false);
	obs_data_set_string(response, "error", code);
}

bool is_local_drive_path(const std::filesystem::path &path)
{
	const std::wstring root = path.root_name().native();
	return root.size() == 2 && root[1] == L':' &&
		   ((root[0] >= L'A' && root[0] <= L'Z') || (root[0] >= L'a' && root[0] <= L'z'));
}

bool normalize_mp4_path(const char *requested, std::string &normalized, const char *&error)
{
	if (!requested || !*requested) {
		error = "invalid_path";
		return false;
	}

	const std::filesystem::path input = std::filesystem::u8path(requested);
	if (!input.is_absolute() || !is_local_drive_path(input)) {
		error = "invalid_path";
		return false;
	}

	const std::wstring extension = input.extension().native();
	if (_wcsicmp(extension.c_str(), L".mp4") != 0) {
		error = "invalid_path";
		return false;
	}

	std::error_code ec;
	const std::filesystem::path canonical = std::filesystem::canonical(input, ec);
	if (ec) {
		error = "file_not_found";
		return false;
	}
	if (!is_local_drive_path(canonical) || !std::filesystem::is_regular_file(canonical, ec) || ec) {
		error = "invalid_path";
		return false;
	}

	const std::u8string utf8 = canonical.u8string();
	normalized.assign(reinterpret_cast<const char *>(utf8.data()), utf8.size());
	error = nullptr;
	return true;
}

std::shared_ptr<source_entry> find_source_entry(obs_source_t *source)
{
	integration_state &shared = state();
	std::lock_guard lock(shared.sources_mutex);
	auto found = shared.sources.find(source);
	return found == shared.sources.end() ? nullptr : found->second;
}

void load_temporary_replay(obs_data_t *request, obs_data_t *response, void *)
{
	callback_scope callback;
	if (!callback.allowed()) {
		set_error(response, "plugin_unloading");
		return;
	}

	try {
		const char *uuid = obs_data_get_string(request, "sourceUuid");
		if (!uuid || !*uuid) {
			set_error(response, "source_not_found");
			return;
		}

		source_reference source(obs_get_source_by_uuid(uuid));
		if (!source.get()) {
			set_error(response, "source_not_found");
			return;
		}
		const char *id = obs_source_get_id(source.get());
		if (!id || strcmp(id, source_id) != 0) {
			set_error(response, "invalid_source");
			return;
		}

		std::string normalized_path;
		const char *path_error = nullptr;
		if (!normalize_mp4_path(obs_data_get_string(request, "file"), normalized_path, path_error)) {
			set_error(response, path_error ? path_error : "invalid_path");
			return;
		}

		std::shared_ptr<source_entry> entry = find_source_entry(source.get());
		if (!entry) {
			set_error(response, "invalid_source");
			return;
		}

		{
			std::lock_guard operation_lock(entry->operation_mutex);
			{
				integration_state &shared = state();
				std::lock_guard sources_lock(shared.sources_mutex);
				auto found = shared.sources.find(source.get());
				if (found == shared.sources.end() || found->second != entry) {
					set_error(response, "invalid_source");
					return;
				}
			}
			if (!entry->auto_play_latest || !entry->enabled) {
				set_error(response, "option_disabled");
				return;
			}
			entry->temporary_path = normalized_path;
			if (entry->active && obs_source_active(source.get())) {
				entry->temporary_path_pending = false;
				replay_frame_worker_update(entry->worker, entry->temporary_path.c_str());
			} else {
				entry->temporary_path_pending = true;
			}
		}

		obs_data_set_bool(response, "success", true);
		obs_data_set_string(response, "sourceUuid", uuid);
		obs_data_set_string(response, "file", normalized_path.c_str());
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] External replay request failed: %s", error.what());
		set_error(response, "request_failed");
	} catch (...) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] External replay request failed unexpectedly");
		set_error(response, "request_failed");
	}
}

} // namespace

extern "C" void osrc_external_replay_register_source(obs_source_t *source, void *worker)
{
	try {
		auto entry = std::make_shared<source_entry>();
		entry->worker = worker;
		integration_state &shared = state();
		std::lock_guard lock(shared.sources_mutex);
		shared.sources[source] = std::move(entry);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not register OSRC source: %s", error.what());
	}
}

extern "C" void osrc_external_replay_update_config(obs_source_t *source, bool auto_play_latest, bool enabled)
{
	std::shared_ptr<source_entry> entry = find_source_entry(source);
	if (!entry)
		return;
	std::lock_guard operation_lock(entry->operation_mutex);
	entry->auto_play_latest = auto_play_latest;
	entry->enabled = enabled;
	if (!auto_play_latest || !enabled) {
		entry->temporary_path.clear();
		entry->temporary_path_pending = false;
	}
}

extern "C" bool osrc_external_replay_activate(obs_source_t *source)
{
	std::shared_ptr<source_entry> entry = find_source_entry(source);
	if (!entry)
		return false;
	std::lock_guard operation_lock(entry->operation_mutex);
	entry->active = true;
	if (entry->temporary_path_pending && !entry->temporary_path.empty()) {
		replay_frame_worker_update(entry->worker, entry->temporary_path.c_str());
		entry->temporary_path.clear();
		entry->temporary_path_pending = false;
		return true;
	}
	return false;
}

extern "C" void osrc_external_replay_deactivate(obs_source_t *source)
{
	std::shared_ptr<source_entry> entry = find_source_entry(source);
	if (!entry)
		return;
	std::lock_guard operation_lock(entry->operation_mutex);
	if (entry->active && !entry->temporary_path_pending)
		entry->temporary_path.clear();
	entry->active = false;
}

extern "C" void osrc_external_replay_unregister_source(obs_source_t *source)
{
	std::shared_ptr<source_entry> entry = find_source_entry(source);
	if (entry) {
		std::lock_guard operation_lock(entry->operation_mutex);
		integration_state &shared = state();
		std::lock_guard sources_lock(shared.sources_mutex);
		auto found = shared.sources.find(source);
		if (found != shared.sources.end() && found->second == entry)
			shared.sources.erase(found);
	}
}

extern "C" void osrc_external_replay_register_vendor(void)
{
	integration_state &shared = state();
	if (obs_websocket_get_api_version() < 3) {
		blog(LOG_WARNING, "[OBS Sport Replay Player] OBS WebSocket vendor API v3 or newer is unavailable");
		return;
	}

	shared.vendor = obs_websocket_register_vendor(vendor_name);
	if (!shared.vendor) {
		blog(LOG_WARNING, "[OBS Sport Replay Player] Could not register OBS WebSocket vendor");
		return;
	}

	shared.request_registered = obs_websocket_vendor_register_request(
		shared.vendor, request_name, load_temporary_replay, nullptr);
	if (!shared.request_registered)
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not register LoadTemporaryReplay request");
}

extern "C" void osrc_external_replay_shutdown(void)
{
	integration_state &shared = state();
	{
		std::lock_guard lock(shared.callbacks_mutex);
		shared.shutting_down = true;
	}

	if (shared.vendor && shared.request_registered) {
		if (!obs_websocket_vendor_unregister_request(shared.vendor, request_name))
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not unregister LoadTemporaryReplay request");
		shared.request_registered = false;
	}

	std::unique_lock lock(shared.callbacks_mutex);
	shared.callbacks_finished.wait(lock, [&shared] { return shared.active_callbacks == 0; });
}