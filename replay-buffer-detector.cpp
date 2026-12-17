#include "replay-buffer-detector.h"

#include <obs.h>
#include <callback/calldata.h>
#include <callback/proc.h>
#include <callback/signal.h>

#include <mutex>
#include <string>
#include <cstring>

namespace {

// TEMPORARY: remove detector diagnostics after Replay Buffer runtime verification.
constexpr const char *detector_log_prefix = "[Pokoto Replay Detector]";

class ReplayBufferDetector {
public:
	bool copy_latest_path(char *buffer, size_t capacity)
	{
		std::lock_guard<std::mutex> lock(mutex_);
		if (latest_path_.empty() || latest_path_.size() >= capacity)
			return false;
		std::memcpy(buffer, latest_path_.c_str(), latest_path_.size() + 1);
		return true;
	}

	void start()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stopping_ = false;
			if (discovery_scheduled_ || output_)
				return;
			discovery_scheduled_ = true;
			discovery_failure_logged_ = false;
		}
		obs_add_tick_callback(discovery_tick, this);
	}

	void stop()
	{
		obs_remove_tick_callback(discovery_tick, this);

		obs_output_t *output = nullptr;
		signal_handler_t *signals = nullptr;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			stopping_ = true;
			discovery_scheduled_ = false;
			output = output_;
			signals = signals_;
			output_ = nullptr;
			signals_ = nullptr;
		}

		if (signals) {
			signal_handler_disconnect(signals, "saved", saved_signal, this);
			signal_handler_disconnect(signals, "stop", stop_signal, this);
		}
		if (output)
			obs_output_release(output);
	}

private:
	static bool find_replay_buffer(void *param, obs_output_t *output)
	{
		if (strcmp(obs_output_get_id(output), "replay_buffer") != 0)
			return true;

		ReplayBufferDetector *detector = static_cast<ReplayBufferDetector *>(param);
		obs_output_t *retained = obs_output_get_ref(output);
		detector->connect_output(retained);
		return false;
	}

	static void discovery_tick(void *param, float seconds)
	{
		UNUSED_PARAMETER(seconds);
		ReplayBufferDetector *detector = static_cast<ReplayBufferDetector *>(param);
		obs_output_t *old_output = nullptr;
		signal_handler_t *old_signals = nullptr;
		{
			std::lock_guard<std::mutex> lock(detector->mutex_);
			if (detector->stopping_)
				return;
			if (detector->reacquire_) {
				old_output = detector->output_;
				old_signals = detector->signals_;
				detector->output_ = nullptr;
				detector->signals_ = nullptr;
				detector->reacquire_ = false;
			}
		}
		if (old_signals) {
			signal_handler_disconnect(old_signals, "saved", saved_signal, detector);
			signal_handler_disconnect(old_signals, "stop", stop_signal, detector);
		}
		if (old_output)
			obs_output_release(old_output);
		obs_enum_outputs(find_replay_buffer, detector);
		{
			std::lock_guard<std::mutex> lock(detector->mutex_);
			if (!detector->output_ && !detector->discovery_failure_logged_) {
				blog(LOG_WARNING, "%s Replay Buffer output 'replay_buffer' was not found during discovery",
					 detector_log_prefix);
				detector->discovery_failure_logged_ = true;
			}
		}
	}

	void connect_output(obs_output_t *output)
	{
		signal_handler_t *signals = obs_output_get_signal_handler(output);
		bool accepted = false;
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (!stopping_ && !output_) {
				output_ = output;
				signals_ = signals;
				discovery_scheduled_ = false;
				accepted = true;
			} else if (output_ == output) {
				discovery_scheduled_ = false;
			}
		}

		if (!accepted) {
			obs_output_release(output);
			return;
		}

		obs_remove_tick_callback(discovery_tick, this);
		signal_handler_connect(signals, "saved", saved_signal, this);
		signal_handler_connect(signals, "stop", stop_signal, this);
		blog(LOG_INFO, "%s attached to Replay Buffer output", detector_log_prefix);
	}

	void schedule_discovery()
	{
		{
			std::lock_guard<std::mutex> lock(mutex_);
			if (stopping_ || discovery_scheduled_)
				return;
			discovery_scheduled_ = true;
			reacquire_ = true;
			discovery_failure_logged_ = false;
		}
		obs_add_tick_callback(discovery_tick, this);
	}

	static void saved_signal(void *param, calldata_t *data)
	{
		ReplayBufferDetector *detector = static_cast<ReplayBufferDetector *>(param);
		blog(LOG_INFO, "%s received Replay Buffer saved event", detector_log_prefix);
		obs_output_t *output = nullptr;
		proc_handler_t *proc = nullptr;
		{
			std::lock_guard<std::mutex> lock(detector->mutex_);
			if (detector->stopping_)
				return;
			output = detector->output_ ? obs_output_get_ref(detector->output_) : nullptr;
			proc = output ? obs_output_get_proc_handler(output) : nullptr;
		}
		UNUSED_PARAMETER(data);
		if (!proc) {
			blog(LOG_WARNING, "%s Replay Buffer procedure handler is missing", detector_log_prefix);
			return;
		}

		calldata_t replay_data;
		calldata_init(&replay_data);
		if (!proc_handler_call(proc, "get_last_replay", &replay_data)) {
			blog(LOG_WARNING, "%s get_last_replay procedure call failed", detector_log_prefix);
		} else {
			const char *path = calldata_string(&replay_data, "path");
			if (path && *path) {
				blog(LOG_INFO, "%s get_last_replay returned path: %s", detector_log_prefix, path);
				std::lock_guard<std::mutex> lock(detector->mutex_);
				if (!detector->stopping_) {
					detector->latest_path_ = path;
					blog(LOG_INFO, "%s copied completed replay path into protected storage", detector_log_prefix);
				}
			} else {
				blog(LOG_WARNING, "%s get_last_replay returned an empty or invalid path", detector_log_prefix);
			}
		}
		calldata_free(&replay_data);
		if (output)
			obs_output_release(output);
	}

	static void stop_signal(void *param, calldata_t *data)
	{
		UNUSED_PARAMETER(data);
		static_cast<ReplayBufferDetector *>(param)->schedule_discovery();
	}

	std::mutex mutex_;
	std::string latest_path_;
	obs_output_t *output_ = nullptr;
	signal_handler_t *signals_ = nullptr;
	bool discovery_scheduled_ = false;
	bool reacquire_ = false;
	bool discovery_failure_logged_ = false;
	bool stopping_ = false;
};

ReplayBufferDetector detector;

} // namespace

extern "C" void replay_buffer_detector_start(void)
{
	detector.start();
}

extern "C" void replay_buffer_detector_stop(void)
{
	detector.stop();
}

extern "C" bool replay_buffer_detector_copy_latest_path(char *buffer, size_t capacity)
{
	if (!buffer || capacity == 0)
		return false;

	return detector.copy_latest_path(buffer, capacity);
}
