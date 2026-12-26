#include "replay-frame-worker.h"
#include "PlaybackController.h"
#include "VideoDecoder.h"

#include <util/platform.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
struct Image {
	std::vector<uint8_t> pixels;
	int width = 0;
	int height = 0;
	int stride = 0;
};

struct StoredFrame {
	std::vector<uint8_t> pixels;
	uint64_t sequence_id = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t stride = 0;
	video_format format = VIDEO_FORMAT_RGBA;
	double pts = 0;
	std::optional<double> duration;
};

struct PendingDecodedFrame {
	uint64_t sequence_id = 0;
	double pts = 0;
	std::optional<double> duration;
};

constexpr int MinimumHistoryMemoryMb = 32;
constexpr int MaximumHistoryMemoryMb = 512;
constexpr int DefaultHistoryMemoryMb = 256;
constexpr double InstantJumpSeconds = 2.0;
// Conservative charge for the deque node and amortized container bookkeeping.
// The C++ allocator's private heap overhead is implementation-dependent and is
// not directly measurable through std::deque.
constexpr size_t HistoryContainerOverheadBytes = 4096;

int clamp_history_memory_mb(int memory_mb)
{
	return std::clamp(memory_mb, MinimumHistoryMemoryMb, MaximumHistoryMemoryMb);
}

bool checked_add_size(size_t left, size_t right, size_t &result)
{
	if (right > std::numeric_limits<size_t>::max() - left)
		return false;
	result = left + right;
	return true;
}

bool history_budget_bytes(int memory_mb, size_t &result)
{
	const auto clamped = static_cast<size_t>(clamp_history_memory_mb(memory_mb));
	if (clamped > std::numeric_limits<size_t>::max() / (1024u * 1024u))
		return false;
	result = clamped * 1024u * 1024u;
	return true;
}

bool dynamic_events_equal(const std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> &left,
				  const std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> &right)
{
	for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i) {
		if (left[i].enabled != right[i].enabled || left[i].time_seconds != right[i].time_seconds ||
			left[i].speed_percent != right[i].speed_percent)
			return false;
	}
	return true;
}

int color_space(const AVFrame &frame)
{
	switch (frame.colorspace) {
	case AVCOL_SPC_BT709: return SWS_CS_ITU709;
	case AVCOL_SPC_FCC: return SWS_CS_FCC;
	case AVCOL_SPC_BT470BG: return SWS_CS_ITU601;
	case AVCOL_SPC_SMPTE170M: return SWS_CS_SMPTE170M;
	case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
	case AVCOL_SPC_BT2020_NCL: return SWS_CS_BT2020;
	default: return frame.width >= 1280 || frame.height > 576 ? SWS_CS_ITU709 : SWS_CS_ITU601;
	}
}

using Scaler = std::unique_ptr<SwsContext, decltype(&sws_freeContext)>;

bool convert_frame(const AVFrame *frame, Image &image, Scaler &scaler, std::string &error)
{
	if (frame->width <= 0 || frame->height <= 0) {
		error = "Decoded frame has invalid dimensions";
		return false;
	}
	const auto format = static_cast<AVPixelFormat>(frame->format);
	const AVPixFmtDescriptor *descriptor = av_pix_fmt_desc_get(format);
	if (!descriptor || (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) || !sws_isSupportedInput(format)) {
		error = "Decoded frame has an unsupported pixel format";
		return false;
	}
	const int size = av_image_get_buffer_size(AV_PIX_FMT_RGBA, frame->width, frame->height, 1);
	if (size < 0) {
		error = "Decoded frame is too large to convert";
		return false;
	}
	scaler.reset(sws_getCachedContext(scaler.release(), frame->width, frame->height, format,
					 frame->width, frame->height, AV_PIX_FMT_RGBA, SWS_BILINEAR,
					 nullptr, nullptr, nullptr));
	if (!scaler) {
		error = "Could not initialize pixel conversion";
		return false;
	}
	const int *coefficients = sws_getCoefficients(color_space(*frame));
	const int full_range = frame->color_range == AVCOL_RANGE_JPEG || (descriptor->flags & AV_PIX_FMT_FLAG_RGB);
	if (sws_setColorspaceDetails(scaler.get(), coefficients, full_range, coefficients, 1, 0, 1 << 16, 1 << 16) < 0) {
		error = "Could not configure pixel color conversion";
		return false;
	}
	image.pixels.resize(static_cast<size_t>(size));
	uint8_t *planes[4] = {};
	int strides[4] = {};
	if (av_image_fill_arrays(planes, strides, image.pixels.data(), AV_PIX_FMT_RGBA, frame->width, frame->height, 1) < 0 ||
		sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, planes, strides) != frame->height) {
		error = "Could not convert decoded frame";
		return false;
	}
	image.width = frame->width;
	image.height = frame->height;
	image.stride = strides[0];
	return true;
}

class FrameWorker {
public:
	enum class CommandType { SetSpeed, ChangeSpeed, TogglePause, NextFrame, PreviousFrame, JumpBack2s, Restart, ClearHistory,
						 ConfigureDynamic, ConfigureHistory };

	enum class CachedJumpLookupStatus { Found, NotCovered, NoUsableHistory, InvalidPosition };

	struct CachedJumpLookupResult {
		CachedJumpLookupStatus status = CachedJumpLookupStatus::InvalidPosition;
		std::optional<double> target_pts;
		std::optional<uint64_t> frame_id;
		std::optional<double> frame_pts;
		std::optional<double> frame_duration;
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t stride = 0;
		video_format format = VIDEO_FORMAT_RGBA;
	};

	explicit FrameWorker(obs_source_t *source) : source_(source), thread_(&FrameWorker::run, this) {}
	~FrameWorker()
	{
		{
			std::lock_guard lock(mutex_);
			stopping_ = true;
			if (active_token_)
				active_token_->requestCancellation();
		}
		changed_.notify_one();
		thread_.join();
	}

	void update(const char *path)
	{
		std::string next = path ? path : "";
		{
			std::lock_guard lock(mutex_);
			reset_media_snapshot_locked();
			path_ = std::move(next);
			++file_generation_;
			++generation_;
			if (active_token_)
				active_token_->requestCancellation();
		}
		publish_clear();
		changed_.notify_one();
	}

	void publish_clear() noexcept
	{
		std::lock_guard publication_lock(publication_mutex_);
		obs_source_output_video(source_, nullptr);
	}

	bool copy_loaded_path(char *buffer, size_t buffer_size) const
	{
		if (!buffer || buffer_size == 0)
			return false;
		std::lock_guard lock(mutex_);
		if (loaded_path_.empty() || loaded_path_.size() + 1 > buffer_size) {
			buffer[0] = '\0';
			return false;
		}
		std::copy(loaded_path_.begin(), loaded_path_.end(), buffer);
		buffer[loaded_path_.size()] = '\0';
		return true;
	}

	int64_t media_get_duration() const noexcept
	{
		std::lock_guard lock(mutex_);
		return seconds_to_milliseconds(media_duration_seconds_);
	}

	int64_t media_get_time() const noexcept
	{
		std::lock_guard lock(mutex_);
		return seconds_to_milliseconds(media_position_seconds_);
	}

	enum obs_media_state media_get_state() const noexcept
	{
		std::lock_guard lock(mutex_);
		return media_state_;
	}

	void configure(bool loop_playback, bool clear_at_eof, bool dynamic_speed_enabled,
			const std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> &events,
			bool frame_history_enabled, int frame_history_memory_mb)
	{
		{
			std::lock_guard lock(mutex_);
			loop_playback_ = loop_playback;
			clear_at_eof_ = clear_at_eof;
			const bool changed = dynamic_speed_enabled_ != dynamic_speed_enabled || !dynamic_events_equal(dynamic_events_, events);
			if (changed) {
				size_t pending_index = command_count_;
				for (size_t i = 0; i < command_count_; ++i) {
					const size_t index = (command_head_ + i) % commands_.size();
					if (commands_[index].type == CommandType::ConfigureDynamic) {
						pending_index = index;
						break;
					}
				}

				bool accepted = false;
				if (pending_index != command_count_) {
					commands_[pending_index].dynamic_speed_enabled = dynamic_speed_enabled;
					commands_[pending_index].dynamic_events = events;
					accepted = true;
				} else if (command_count_ == commands_.size()) {
					blog(LOG_WARNING, "[OBS Sport Replay Player] Command queue is full; dynamic speed configuration rejected");
				} else {
					Command &command = commands_[(command_head_ + command_count_) % commands_.size()];
					command = {CommandType::ConfigureDynamic, 0, file_generation_};
					command.dynamic_speed_enabled = dynamic_speed_enabled;
					command.dynamic_events = events;
					++command_count_;
					accepted = true;
				}
				if (accepted) {
					dynamic_speed_enabled_ = dynamic_speed_enabled;
					dynamic_events_ = events;
				}
			}
		}
		changed_.notify_one();
	}

	void enqueue(CommandType type, int value = 0)
	{
		{
			std::lock_guard lock(mutex_);
			if (stopping_)
				return;
			if (command_count_ == commands_.size()) {
				if (type == CommandType::ClearHistory) {
					clear_history_pending_ = true;
					changed_.notify_one();
					return;
				}
				blog(LOG_WARNING, "[OBS Sport Replay Player] Command queue is full; command rejected");
				return;
			}
			commands_[(command_head_ + command_count_) % commands_.size()] = {type, value, file_generation_};
			++command_count_;
		}
		changed_.notify_one();
	}

private:
	static int64_t seconds_to_milliseconds(const std::optional<double> &seconds) noexcept
	{
		if (!seconds || !std::isfinite(*seconds) || *seconds < 0)
			return 0;
		const double milliseconds = *seconds * 1000.0;
		if (!std::isfinite(milliseconds) || milliseconds >= static_cast<double>(std::numeric_limits<int64_t>::max()))
			return std::numeric_limits<int64_t>::max();
		return static_cast<int64_t>(std::llround(milliseconds));
	}

	void reset_media_snapshot_locked() noexcept
	{
		media_duration_seconds_.reset();
		media_position_seconds_.reset();
		media_state_ = OBS_MEDIA_STATE_NONE;
		media_ended_signal_emitted_ = false;
	}

	void set_media_position(double pts) noexcept
	{
		if (!std::isfinite(pts))
			return;
		std::lock_guard lock(mutex_);
		if (!first_media_pts_ || !std::isfinite(*first_media_pts_))
			return;
		media_position_seconds_ = std::max(0.0, pts - *first_media_pts_);
	}

	void set_media_duration(const std::optional<double> &duration) noexcept
	{
		std::lock_guard lock(mutex_);
		if (duration && std::isfinite(*duration) && *duration >= 0)
			media_duration_seconds_ = *duration;
		else
			media_duration_seconds_.reset();
	}

	struct Command {
		CommandType type = CommandType::SetSpeed;
		int value = 0;
		uint64_t file_generation = 0;
		bool dynamic_speed_enabled = false;
		std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> dynamic_events{};
		bool frame_history_enabled = true;
		int frame_history_memory_mb = DefaultHistoryMemoryMb;
	};

	struct ScheduledEvent {
		int time_seconds = 0;
		int speed_percent = 100;
	};

	static int clamp_speed(int speed) { return std::clamp(speed, 20, 100); }

	static int clamp_event_time(int time_seconds) { return std::clamp(time_seconds, 0, 3600); }

	void build_schedule(bool enabled,
			   const std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> &events)
	{
		scheduled_count_ = 0;
		if (!enabled)
			return;
		for (size_t i = 0; i < REPLAY_FRAME_WORKER_EVENT_COUNT; ++i) {
			if (!events[i].enabled)
				continue;
			scheduled_events_[scheduled_count_++] = {
				clamp_event_time(events[i].time_seconds), clamp_speed(events[i].speed_percent)};
		}
		std::stable_sort(scheduled_events_.begin(), scheduled_events_.begin() + scheduled_count_,
					 [](const ScheduledEvent &left, const ScheduledEvent &right) {
						 return left.time_seconds < right.time_seconds;
					 });
	}

	void apply_due_events(replaycore::PlaybackController &clock, double position)
	{
		while (next_event_index_ < scheduled_count_ && scheduled_events_[next_event_index_].time_seconds <= position) {
			clock.setSpeed(scheduled_events_[next_event_index_].speed_percent);
			dynamic_event_applied_ = true;
			++next_event_index_;
		}
	}

	void reconcile_dynamic_schedule(replaycore::PlaybackController &clock, double position)
	{
		next_event_index_ = 0;
		dynamic_event_applied_ = false;
		int active_speed = base_speed_;
		while (next_event_index_ < scheduled_count_ &&
			scheduled_events_[next_event_index_].time_seconds <= position) {
			active_speed = scheduled_events_[next_event_index_].speed_percent;
			dynamic_event_applied_ = true;
			++next_event_index_;
		}
		clock.setSpeed(dynamic_event_applied_ ? active_speed : base_speed_);
	}

	void initialize_schedule(replaycore::PlaybackController &clock)
	{
		active_dynamic_enabled_ = dynamic_speed_enabled_;
		active_dynamic_events_ = dynamic_events_;
		build_schedule(active_dynamic_enabled_, active_dynamic_events_);
		next_event_index_ = 0;
		dynamic_event_applied_ = false;
		if (active_dynamic_enabled_ && scheduled_count_ != 0)
			apply_due_events(clock, 0.0);
		if (!dynamic_event_applied_)
			clock.setSpeed(base_speed_);
		schedule_initialized_ = true;
	}

	void apply_dynamic_configuration(replaycore::PlaybackController &clock, bool enabled,
					const std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> &events,
					bool playing)
	{
		if (playing && schedule_initialized_ && active_dynamic_enabled_ == enabled &&
			dynamic_events_equal(active_dynamic_events_, events))
			return;
		active_dynamic_enabled_ = enabled;
		active_dynamic_events_ = events;
		build_schedule(active_dynamic_enabled_, active_dynamic_events_);
		next_event_index_ = 0;
		dynamic_event_applied_ = false;
		if (playing && active_dynamic_enabled_ && scheduled_count_ != 0)
			apply_due_events(clock, clock.position());
		if (!dynamic_event_applied_)
			clock.setSpeed(base_speed_);
		schedule_initialized_ = playing;
	}

	void clear_history() noexcept
	{
		history_.clear();
		history_used_bytes_ = 0;
		displayed_frame_id_.reset();
		navigation_cursor_id_.reset();
		newest_retained_frame_id_.reset();
	}

	void synchronize_history_navigation_state() noexcept
	{
		if (history_.empty()) {
			navigation_cursor_id_.reset();
			newest_retained_frame_id_.reset();
			displayed_frame_id_.reset();
			return;
		}

		newest_retained_frame_id_ = history_.back().sequence_id;
		bool cursor_found = false;
		bool displayed_found = false;
		for (const auto &frame : history_) {
			cursor_found = cursor_found ||
				(navigation_cursor_id_ && frame.sequence_id == *navigation_cursor_id_);
			displayed_found = displayed_found ||
				(displayed_frame_id_ && frame.sequence_id == *displayed_frame_id_);
		}
		if (!cursor_found)
			navigation_cursor_id_ = newest_retained_frame_id_;
		if (!displayed_found)
			displayed_frame_id_.reset();
	}

	void trim_history() noexcept
	{
		while (!history_.empty() && history_used_bytes_ > history_budget_bytes_) {
			size_t entry_bytes = 0;
			if (!history_entry_bytes(history_.front(), entry_bytes) || entry_bytes > history_used_bytes_) {
				clear_history();
				return;
			}
			history_used_bytes_ -= entry_bytes;
			history_.pop_front();
			synchronize_history_navigation_state();
		}
	}

	static bool history_entry_bytes(const StoredFrame &frame, size_t &result) noexcept
	{
		size_t with_metadata = 0;
		if (!checked_add_size(sizeof(StoredFrame), frame.pixels.capacity(), with_metadata))
			return false;
		return checked_add_size(with_metadata, HistoryContainerOverheadBytes, result);
	}

	bool retain_presented_frame(const Image &image, double pts, std::optional<double> duration,
							uint64_t sequence_id)
	{
		if (!frame_history_enabled_active_ || !history_collection_active_)
			return false;

		StoredFrame stored;
		try {
			stored.pixels.assign(image.pixels.begin(), image.pixels.end());
		} catch (const std::exception &error) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not allocate frame history pixels: %s", error.what());
			return false;
		} catch (...) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not allocate frame history pixels");
			return false;
		}
		stored.sequence_id = sequence_id;
		stored.width = static_cast<uint32_t>(image.width);
		stored.height = static_cast<uint32_t>(image.height);
		stored.stride = static_cast<uint32_t>(image.stride);
		stored.format = VIDEO_FORMAT_RGBA;
		stored.pts = pts;
		stored.duration = duration;
		size_t candidate_bytes = 0;
		if (!history_entry_bytes(stored, candidate_bytes) || candidate_bytes > history_budget_bytes_)
			return false;

		while (!history_.empty() && history_used_bytes_ > history_budget_bytes_ - candidate_bytes) {
			size_t entry_bytes = 0;
			if (!history_entry_bytes(history_.front(), entry_bytes) || entry_bytes > history_used_bytes_) {
				clear_history();
				break;
			}
			history_used_bytes_ -= entry_bytes;
			history_.pop_front();
		}

		if (history_used_bytes_ > history_budget_bytes_ - candidate_bytes)
			return false;

		try {
			history_.push_back(std::move(stored));
		} catch (const std::exception &error) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not retain presented frame for history: %s", error.what());
			return false;
		} catch (...) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not retain presented frame for history");
			return false;
		}
		history_used_bytes_ += candidate_bytes;
		navigation_cursor_id_ = sequence_id;
		synchronize_history_navigation_state();
		return true;
	}

	void record_presented_frame(uint64_t sequence_id, double pts, std::optional<double> duration,
							bool retained) noexcept
	{
		displayed_frame_id_ = retained ? std::optional<uint64_t>(sequence_id) : std::nullopt;
		displayed_pts_ = pts;
		logical_video_position_pts_ = pts;
		displayed_duration_ = duration;
	}

	std::optional<size_t> history_index(uint64_t sequence_id) const noexcept
	{
		for (size_t index = 0; index < history_.size(); ++index) {
			if (history_[index].sequence_id == sequence_id)
				return index;
		}
		return std::nullopt;
	}

	StoredFrame *find_history_frame(uint64_t sequence_id) noexcept
	{
		const auto index = history_index(sequence_id);
		return index ? &history_[*index] : nullptr;
	}

	StoredFrame *previous_cached_frame() noexcept
	{
		if (!displayed_frame_id_ || !navigation_cursor_id_ || *displayed_frame_id_ != *navigation_cursor_id_)
			return nullptr;
		const auto index = history_index(*navigation_cursor_id_);
		if (!index || *index == 0)
			return nullptr;
		return &history_[*index - 1];
	}

	StoredFrame *next_cached_frame() noexcept
	{
		if (!navigation_cursor_id_)
			return nullptr;
		const auto index = history_index(*navigation_cursor_id_);
		if (!index || *index + 1 >= history_.size())
			return nullptr;
		return &history_[*index + 1];
	}

	std::optional<double> calculate_jump_target_pts(double seconds) const noexcept
	{
		if (!displayed_pts_ || !first_media_pts_ || !std::isfinite(*displayed_pts_) ||
			!std::isfinite(*first_media_pts_) || !std::isfinite(seconds) || seconds < 0)
			return std::nullopt;
		const double target = std::max(*first_media_pts_, *displayed_pts_ - seconds);
		if (!std::isfinite(target))
			return std::nullopt;
		return target;
	}

	CachedJumpLookupResult lookup_cached_jump_target(double seconds) const noexcept
	{
		CachedJumpLookupResult result;
		result.target_pts = calculate_jump_target_pts(seconds);
		if (!result.target_pts)
			return result;
		if (!frame_history_enabled_active_ || !history_collection_active_ || history_.empty()) {
			result.status = CachedJumpLookupStatus::NoUsableHistory;
			return result;
		}

		const StoredFrame &oldest = history_.front();
		const StoredFrame &newest = history_.back();
		if (!std::isfinite(oldest.pts) || !std::isfinite(newest.pts) ||
			*result.target_pts < oldest.pts || *result.target_pts > newest.pts) {
			result.status = CachedJumpLookupStatus::NotCovered;
			return result;
		}

		const StoredFrame *selected = nullptr;
		for (const StoredFrame &frame : history_) {
			if (!std::isfinite(frame.pts) || frame.pts > *result.target_pts)
				continue;
			if (!selected || frame.pts > selected->pts ||
				(frame.pts == selected->pts && frame.sequence_id > selected->sequence_id))
				selected = &frame;
		}
		if (!selected) {
			result.status = CachedJumpLookupStatus::NotCovered;
			return result;
		}

		result.status = CachedJumpLookupStatus::Found;
		result.frame_id = selected->sequence_id;
		result.frame_pts = selected->pts;
		result.frame_duration = selected->duration;
		result.width = selected->width;
		result.height = selected->height;
		result.stride = selected->stride;
		result.format = selected->format;
		return result;
	}

	CachedJumpLookupStatus execute_cached_jump(replaycore::PlaybackController &clock, uint64_t generation) noexcept
	{
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_)
				return CachedJumpLookupStatus::InvalidPosition;
		}

		const auto lookup = lookup_cached_jump_target(InstantJumpSeconds);
		if (lookup.status != CachedJumpLookupStatus::Found || !lookup.frame_id)
			return lookup.status;

		StoredFrame *target = find_history_frame(*lookup.frame_id);
		if (!target || !std::isfinite(target->pts))
			return CachedJumpLookupStatus::InvalidPosition;

		clock.pause();
		if (active_dynamic_enabled_ && first_media_pts_ && std::isfinite(*first_media_pts_))
			reconcile_dynamic_schedule(clock, std::max(0.0, target->pts - *first_media_pts_));
		if (!output_cached_frame(clock, *target, std::nullopt, true, generation))
			return CachedJumpLookupStatus::InvalidPosition;
		clock.resume();
		return CachedJumpLookupStatus::Found;
	}

	CachedJumpLookupStatus execute_decoder_jump(replaycore::VideoDecoder &decoder,
				replaycore::PlaybackController &clock, Scaler &scaler, Image &image,
				std::optional<PendingDecodedFrame> &pending_decoded_frame, bool &presented,
				uint64_t generation, double target_pts)
	{
		if (!std::isfinite(target_pts) || !first_media_pts_ || !std::isfinite(*first_media_pts_) ||
			target_pts < *first_media_pts_)
			return CachedJumpLookupStatus::InvalidPosition;
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_)
				return CachedJumpLookupStatus::InvalidPosition;
		}

		clock.pause();
		if (!decoder.seekToFrame(target_pts, *first_media_pts_)) {
			if (decoder.operationWasCancelled())
				return CachedJumpLookupStatus::InvalidPosition;
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not seek to instant-jump target: %s",
				decoder.lastError().c_str());
			return CachedJumpLookupStatus::InvalidPosition;
		}
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_)
				return CachedJumpLookupStatus::InvalidPosition;
		}

		const AVFrame *decoded = decoder.frame();
		if (!decoded || (decoded->flags & (AV_FRAME_FLAG_CORRUPT | AV_FRAME_FLAG_DISCARD))) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Instant-jump seek returned no usable frame");
			return CachedJumpLookupStatus::InvalidPosition;
		}
		std::string error;
		if (!convert_frame(decoded, image, scaler, error)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not convert instant-jump frame: %s", error.c_str());
			return CachedJumpLookupStatus::InvalidPosition;
		}
		const auto frame_pts = decoder.frameTimestampSeconds();
		if (!frame_pts || !std::isfinite(*frame_pts)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Instant-jump frame has no valid timestamp");
			return CachedJumpLookupStatus::InvalidPosition;
		}
		const auto frame_duration = decoder.frameDurationSeconds();
		if (frame_duration && (!std::isfinite(*frame_duration) || *frame_duration < 0)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Instant-jump frame has an invalid duration");
			return CachedJumpLookupStatus::InvalidPosition;
		}

		clear_history();
		displayed_pts_.reset();
		displayed_duration_.reset();
		logical_video_position_pts_.reset();
		decoder_frontier_id_.reset();
		decoder_frontier_pts_.reset();
		pending_navigation_command_.reset();
		pending_decoded_frame.reset();

		const uint64_t frame_sequence_id = next_frame_sequence_++;
		decoder_frontier_id_ = frame_sequence_id;
		decoder_frontier_pts_ = *frame_pts;
		if (active_dynamic_enabled_)
			reconcile_dynamic_schedule(clock, std::max(0.0, *frame_pts - *first_media_pts_));
		if (last_output_timestamp_ == std::numeric_limits<uint64_t>::max()) {
			blog(LOG_ERROR, "[OBS Sport Replay Player] Output timestamp overflow");
			return CachedJumpLookupStatus::InvalidPosition;
		}
		if (decoder.operationWasCancelled())
			return CachedJumpLookupStatus::InvalidPosition;
		std::lock_guard publication_lock(publication_mutex_);
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_ ||
				(active_token_ && active_token_->isCancellationRequested()))
				return CachedJumpLookupStatus::InvalidPosition;
		}
		obs_source_frame frame = {};
		frame.data[0] = image.pixels.data();
		frame.linesize[0] = static_cast<uint32_t>(image.stride);
		frame.width = static_cast<uint32_t>(image.width);
		frame.height = static_cast<uint32_t>(image.height);
		frame.timestamp = std::max(os_gettime_ns(), last_output_timestamp_ + 1);
		frame.format = VIDEO_FORMAT_RGBA;
		frame.full_range = true;
		obs_source_output_video(source_, &frame);
		last_output_timestamp_ = frame.timestamp;
		clock.framePresented(frame_duration);
		if (!clock.rebaseToPresentedFrame(*frame_pts, frame_duration,
				replaycore::PlaybackController::Clock::now())) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not rebase clock after instant-jump seek");
			return CachedJumpLookupStatus::InvalidPosition;
		}
		try {
			const bool retained = retain_presented_frame(image, *frame_pts, frame_duration, frame_sequence_id);
			record_presented_frame(frame_sequence_id, *frame_pts, frame_duration, retained);
		} catch (const std::bad_alloc &) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not retain instant-jump frame for history");
			record_presented_frame(frame_sequence_id, *frame_pts, frame_duration, false);
		}
		presented = true;
		clock.resume();
		return CachedJumpLookupStatus::Found;
	}

	CachedJumpLookupStatus execute_instant_jump(replaycore::VideoDecoder &decoder,
				replaycore::PlaybackController &clock, Scaler &scaler, Image &image,
				std::optional<PendingDecodedFrame> &pending_decoded_frame, bool &presented,
				uint64_t generation)
	{
		const auto lookup = lookup_cached_jump_target(InstantJumpSeconds);
		if (lookup.status == CachedJumpLookupStatus::Found)
			return execute_cached_jump(clock, generation);
		if ((lookup.status != CachedJumpLookupStatus::NotCovered &&
			lookup.status != CachedJumpLookupStatus::NoUsableHistory) || !lookup.target_pts)
			return lookup.status;
		return execute_decoder_jump(decoder, clock, scaler, image, pending_decoded_frame, presented,
			generation, *lookup.target_pts);
	}

	bool output_cached_frame(replaycore::PlaybackController &clock, StoredFrame &stored,
						std::optional<double> target, bool rebase_after, uint64_t generation) noexcept
	{
		if (last_output_timestamp_ == std::numeric_limits<uint64_t>::max()) {
			blog(LOG_ERROR, "[OBS Sport Replay Player] Output timestamp overflow");
			return false;
		}
		if (target)
			apply_due_events(clock, *target);

		std::lock_guard publication_lock(publication_mutex_);
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_)
				return false;
		}
		obs_source_frame frame = {};
		frame.data[0] = stored.pixels.data();
		frame.linesize[0] = stored.stride;
		frame.width = stored.width;
		frame.height = stored.height;
		frame.timestamp = std::max(os_gettime_ns(), last_output_timestamp_ + 1);
		frame.format = stored.format;
		frame.full_range = true;
		obs_source_output_video(source_, &frame);
		last_output_timestamp_ = frame.timestamp;
		clock.framePresented(stored.duration);
		set_media_position(stored.pts);
		if (rebase_after &&
			!clock.rebaseToPresentedFrame(stored.pts, stored.duration,
				replaycore::PlaybackController::Clock::now())) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] Could not rebase clock after cached frame navigation");
			return false;
		}
		navigation_cursor_id_ = stored.sequence_id;
		record_presented_frame(stored.sequence_id, stored.pts, stored.duration, true);
		return true;
	}

	void reset_playback_navigation_state() noexcept
	{
		clear_history();
		displayed_pts_.reset();
		displayed_duration_.reset();
		logical_video_position_pts_.reset();
		decoder_frontier_id_.reset();
		decoder_frontier_pts_.reset();
		first_media_pts_.reset();
		next_frame_sequence_ = 1;
		pending_navigation_command_.reset();
		pending_instant_jump_ = false;
	}

	bool apply_commands(replaycore::PlaybackController &clock, bool playing)
	{
		if (pending_navigation_command_)
			return false;
		if (clear_history_pending_) {
			clear_history_pending_ = false;
			history_collection_active_ = false;
			clear_history();
		}
		while (command_count_ != 0) {
			const auto command = commands_[command_head_];
			command_head_ = (command_head_ + 1) % commands_.size();
			--command_count_;
			switch (command.type) {
			case CommandType::SetSpeed:
				base_speed_ = clamp_speed(command.value);
				if (!active_dynamic_enabled_ || !schedule_initialized_ || !dynamic_event_applied_ || scheduled_count_ == 0)
					clock.setSpeed(base_speed_);
				break;
			case CommandType::ChangeSpeed:
				clock.changeSpeed(command.value);
				break;
			case CommandType::TogglePause:
				if (playing && command.file_generation == file_generation_) {
					clock.togglePause();
					media_state_ = clock.paused() ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING;
				}
				break;
			case CommandType::NextFrame:
				if (playing && command.file_generation == file_generation_) {
					pending_navigation_command_ = CommandType::NextFrame;
					media_state_ = OBS_MEDIA_STATE_PAUSED;
				}
				return false;
			case CommandType::PreviousFrame:
				if (playing && command.file_generation == file_generation_) {
					pending_navigation_command_ = CommandType::PreviousFrame;
					media_state_ = OBS_MEDIA_STATE_PAUSED;
				}
				return false;
			case CommandType::JumpBack2s:
				if (playing && command.file_generation == file_generation_) {
					pending_instant_jump_ = true;
					media_state_ = OBS_MEDIA_STATE_PAUSED;
				}
				return false;
			case CommandType::Restart:
				if (command.file_generation == file_generation_) {
					if (path_.empty()) {
						blog(LOG_WARNING, "[OBS Sport Replay Player] Cannot restart without a selected file");
						break;
					}
					if (active_token_)
						active_token_->requestCancellation();
					++generation_;
					reset_media_snapshot_locked();
					clear_output_pending_ = true;
					return true;
				}
				break;
			case CommandType::ClearHistory:
				history_collection_active_ = false;
				clear_history();
				break;
			case CommandType::ConfigureDynamic:
				apply_dynamic_configuration(clock, command.dynamic_speed_enabled, command.dynamic_events, playing);
				break;
			case CommandType::ConfigureHistory:
				frame_history_enabled_active_ = command.frame_history_enabled;
				if (!history_budget_bytes(command.frame_history_memory_mb, history_budget_bytes_))
					history_budget_bytes_ = static_cast<size_t>(DefaultHistoryMemoryMb) * 1024u * 1024u;
				if (!frame_history_enabled_active_)
					clear_history();
				else
					trim_history();
				break;
			}
		}

		return false;
	}

	void play(const std::string &path, uint64_t generation)
	{
		reset_playback_navigation_state();
		history_collection_active_ = false;
		const auto local_path = std::filesystem::u8path(path);
		std::error_code ec;
		if (!local_path.is_absolute() || local_path.root_name().native().size() != 2 ||
			!std::filesystem::is_regular_file(local_path, ec)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(),
				 ec ? ec.message().c_str() : "Select an existing local file");
			return;
		}

		auto token = std::make_shared<replaycore::CancellationToken>();
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_)
				return;
			active_token_ = token;
			active_token_generation_ = generation;
		}
		auto clear_token = [this, token, generation](void *) noexcept {
			std::lock_guard lock(mutex_);
			if (active_token_ == token && active_token_generation_ == generation)
				active_token_.reset();
		};
		std::unique_ptr<void, decltype(clear_token)> token_cleanup(nullptr, clear_token);
		replaycore::VideoDecoder decoder;
		decoder.setCancellationToken(token);
		if (!decoder.openFile(path)) {
			if (decoder.operationWasCancelled() || token->isCancellationRequested())
				return;
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), decoder.lastError().c_str());
			return;
		}
		history_collection_active_ = true;
		{
			std::lock_guard lock(mutex_);
			if (stopping_ || generation != generation_ || token->isCancellationRequested())
				return;
			loaded_path_ = path;
		}
		set_media_duration(decoder.durationSeconds());
		{
			std::lock_guard lock(mutex_);
			media_state_ = OBS_MEDIA_STATE_PLAYING;
		}
		replaycore::PlaybackController clock;
		{
			std::lock_guard lock(mutex_);
			clock.setSpeed(base_speed_);
			initialize_schedule(clock);
		}
		Scaler scaler(nullptr, sws_freeContext);
		Image image;
		bool presented = false;
		std::optional<PendingDecodedFrame> pending_decoded_frame;
		for (;;) {
			bool stepping_frame = false;
			bool previous_frame_requested = false;
			bool instant_jump_requested = false;
			bool use_cached_frame = false;
			bool use_pending_decoded_frame = false;
			std::optional<uint64_t> cached_frame_id;
			{
				std::unique_lock lock(mutex_);
				for (;;) {
					if (stopping_ || generation != generation_ || apply_commands(clock, true))
						return;
					if (pending_instant_jump_) {
						pending_instant_jump_ = false;
						instant_jump_requested = true;
						break;
					}
					if (pending_navigation_command_) {
						const auto command = *pending_navigation_command_;
						pending_navigation_command_.reset();
						clock.pause();
						if (command == CommandType::PreviousFrame) {
							previous_frame_requested = true;
							break;
						}
						if (StoredFrame *next = next_cached_frame())
							cached_frame_id = next->sequence_id;
						use_cached_frame = cached_frame_id.has_value();
						if (!use_cached_frame && pending_decoded_frame)
							use_pending_decoded_frame = true;
						stepping_frame = true;
						break;
					}
					if (!clock.paused())
					{
						if (StoredFrame *next = next_cached_frame()) {
							cached_frame_id = next->sequence_id;
							use_cached_frame = true;
							break;
						}
						break;
					}
					changed_.wait(lock, [&] {
						return stopping_ || generation != generation_ || command_count_ != 0 || clear_history_pending_ ||
							pending_navigation_command_.has_value();
					});
				}
			}
			if (instant_jump_requested) {
				const auto lookup = lookup_cached_jump_target(InstantJumpSeconds);
				if (lookup.status == CachedJumpLookupStatus::InvalidPosition || !lookup.target_pts)
					continue;
				if (execute_instant_jump(decoder, clock, scaler, image, pending_decoded_frame, presented,
						generation) != CachedJumpLookupStatus::Found)
					return;
				continue;
			}
			if (previous_frame_requested) {
				StoredFrame *previous = previous_cached_frame();
				if (previous && first_media_pts_) {
					reconcile_dynamic_schedule(clock, std::max(0.0, previous->pts - *first_media_pts_));
					if (!output_cached_frame(clock, *previous, std::nullopt, true, generation))
						return;
				}
				continue;
			}
			if (use_cached_frame) {
				StoredFrame *cached_frame = cached_frame_id ? find_history_frame(*cached_frame_id) : nullptr;
				if (!cached_frame)
					continue;
				const auto target = clock.scheduleFrame(cached_frame->pts);
				if (!target || !std::isfinite(*target)) {
					blog(LOG_WARNING, "[OBS Sport Replay Player] Could not schedule cached frame navigation");
					continue;
				}
				std::unique_lock lock(mutex_);
				bool previous_during_wait = false;
				for (;;) {
					if (stopping_ || generation != generation_ || apply_commands(clock, true))
						return;
					if (pending_navigation_command_) {
						const auto command = *pending_navigation_command_;
						pending_navigation_command_.reset();
						clock.pause();
						if (command == CommandType::PreviousFrame) {
							previous_during_wait = true;
							break;
						}
						stepping_frame = true;
						break;
					}
					if (stepping_frame)
						break;
					const auto remaining = clock.secondsUntil(*target);
					if (!remaining) {
						changed_.wait(lock, [&] {
							return stopping_ || generation != generation_ || command_count_ != 0 ||
								pending_navigation_command_.has_value();
						});
						continue;
					}
					if (*remaining <= 0)
						break;
					changed_.wait_for(lock, std::chrono::duration<double>(std::min(*remaining, 1.0)));
				}
				lock.unlock();
				if (previous_during_wait) {
					StoredFrame *previous = previous_cached_frame();
					if (previous && first_media_pts_) {
						reconcile_dynamic_schedule(clock, std::max(0.0, previous->pts - *first_media_pts_));
						if (!output_cached_frame(clock, *previous, std::nullopt, true, generation))
							return;
					}
					continue;
				}
				cached_frame = cached_frame_id ? find_history_frame(*cached_frame_id) : nullptr;
				if (!cached_frame)
					continue;
				if (!output_cached_frame(clock, *cached_frame, target, stepping_frame, generation))
					return;
				continue;
			}
			if (!use_pending_decoded_frame) {
				const auto result = decoder.readNextFrame();
				if (result != replaycore::VideoDecoder::ReadResult::Frame) {
					if (decoder.operationWasCancelled() || token->isCancellationRequested())
						return;
					if (result == replaycore::VideoDecoder::ReadResult::Error)
						blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), decoder.lastError().c_str());
					else if (!presented)
						blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Video contains no valid frames", path.c_str());
					if (result == replaycore::VideoDecoder::ReadResult::EndOfFile) {
						bool clear_video = false;
						bool emit_media_ended = false;
						{
							std::lock_guard lock(mutex_);
							if (stopping_ || generation != generation_)
								return;
							if (stepping_frame)
								return;
							if (loop_playback_ && presented) {
								++generation_;
								media_position_seconds_ = 0.0;
								media_state_ = OBS_MEDIA_STATE_PLAYING;
							} else {
								media_position_seconds_ = media_duration_seconds_;
								media_state_ = OBS_MEDIA_STATE_ENDED;
								if (!media_ended_signal_emitted_) {
									media_ended_signal_emitted_ = true;
									emit_media_ended = true;
								}
							}
							if (clear_at_eof_)
								clear_video = true;
						}
						if (emit_media_ended)
							obs_source_media_ended(source_);
						if (clear_video)
							publish_clear();
					}
					return;
				}
				const AVFrame *decoded = decoder.frame();
				if (!decoded) {
					blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Decoder returned a missing frame", path.c_str());
					return;
				}
				if (decoded->flags & (AV_FRAME_FLAG_CORRUPT | AV_FRAME_FLAG_DISCARD))
					continue;
				if (decoder.operationWasCancelled() || token->isCancellationRequested())
					return;

				std::string error;
				if (!convert_frame(decoded, image, scaler, error)) {
					blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), error.c_str());
					return;
				}
				const auto frame_pts = decoder.frameTimestampSeconds();
				const auto frame_duration = decoder.frameDurationSeconds();
				if (!frame_pts || !std::isfinite(*frame_pts)) {
					blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Missing or invalid decoded frame timestamp", path.c_str());
					return;
				}
				if (!first_media_pts_)
					first_media_pts_ = *frame_pts;
				const uint64_t frame_sequence_id = next_frame_sequence_++;
				pending_decoded_frame = PendingDecodedFrame{frame_sequence_id, *frame_pts, frame_duration};
				decoder_frontier_id_ = frame_sequence_id;
				decoder_frontier_pts_ = *frame_pts;
			}
			if (!pending_decoded_frame)
				return;
			const double frame_pts = pending_decoded_frame->pts;
			const auto frame_duration = pending_decoded_frame->duration;
			const uint64_t frame_sequence_id = pending_decoded_frame->sequence_id;
			const auto target = clock.scheduleFrame(frame_pts);
			if (!target || !std::isfinite(*target)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Missing, invalid or decreasing frame timestamp", path.c_str());
				return;
			}

			std::unique_lock lock(mutex_);
			bool previous_during_wait = false;
			for (;;) {
				if (stopping_ || generation != generation_ || apply_commands(clock, true))
					return;
				if (pending_navigation_command_) {
					const auto command = *pending_navigation_command_;
					pending_navigation_command_.reset();
					clock.pause();
					media_state_ = OBS_MEDIA_STATE_PAUSED;
					if (command == CommandType::PreviousFrame)
						previous_during_wait = true;
					else
						stepping_frame = true;
					break;
				}
				if (stepping_frame)
					break;
				const auto remaining = clock.secondsUntil(*target);
				if (!remaining) {
					changed_.wait(lock, [&] {
						return stopping_ || generation != generation_ || command_count_ != 0 ||
							pending_navigation_command_.has_value();
					});
					continue;
				}
				if (*remaining <= 0)
					break;
				changed_.wait_for(lock, std::chrono::duration<double>(std::min(*remaining, 1.0)));
			}
			lock.unlock();
			if (previous_during_wait) {
				StoredFrame *previous = previous_cached_frame();
				if (previous && first_media_pts_) {
					reconcile_dynamic_schedule(clock, std::max(0.0, previous->pts - *first_media_pts_));
					if (!output_cached_frame(clock, *previous, std::nullopt, true, generation))
						return;
				}
				continue;
			}
			apply_due_events(clock, *target);
			if (decoder.operationWasCancelled() || token->isCancellationRequested())
				return;
			std::lock_guard publication_lock(publication_mutex_);
			{
				std::lock_guard state_lock(mutex_);
				if (stopping_ || generation != generation_ || active_token_ != token ||
					token->isCancellationRequested())
					return;
			}
			if (last_output_timestamp_ == std::numeric_limits<uint64_t>::max()) {
			blog(LOG_ERROR, "[OBS Sport Replay Player] Output timestamp overflow");
				return;
			}
			obs_source_frame frame = {};
			frame.data[0] = image.pixels.data();
			frame.linesize[0] = static_cast<uint32_t>(image.stride);
			frame.width = static_cast<uint32_t>(image.width);
			frame.height = static_cast<uint32_t>(image.height);
			frame.timestamp = std::max(os_gettime_ns(), last_output_timestamp_ + 1);
			frame.format = VIDEO_FORMAT_RGBA;
			frame.full_range = true;
			obs_source_output_video(source_, &frame);
			last_output_timestamp_ = frame.timestamp;
			clock.framePresented(frame_duration);
			set_media_position(frame_pts);
			if (stepping_frame &&
				!clock.rebaseToPresentedFrame(frame_pts, frame_duration, replaycore::PlaybackController::Clock::now())) {
				blog(LOG_WARNING, "[OBS Sport Replay Player] Could not rebase clock after next-frame step");
				return;
			}
			try {
				const bool retained = retain_presented_frame(image, frame_pts, frame_duration, frame_sequence_id);
				record_presented_frame(frame_sequence_id, frame_pts, frame_duration, retained);
			} catch (const std::bad_alloc &) {
				blog(LOG_WARNING, "[OBS Sport Replay Player] Could not retain presented frame for history");
				record_presented_frame(frame_sequence_id, frame_pts, frame_duration, false);
			}
			pending_decoded_frame.reset();
			presented = true;
		}
	}

	void run() noexcept
	{
		try {
			uint64_t handled = 0;
			for (;;) {
				std::string path;
				uint64_t generation;
				bool clear_output;
				{
					std::unique_lock lock(mutex_);
					changed_.wait(lock, [&] {
						return stopping_ || generation_ != handled || command_count_ != 0 || clear_history_pending_;
					});
					if (stopping_)
						return;
					if (generation_ == handled) {
						replaycore::PlaybackController clock;
						clock.setSpeed(base_speed_);
						apply_commands(clock, false);
						continue;
					}
					generation = generation_;
					handled = generation;
					path = path_;
					clear_output = clear_output_pending_;
					clear_output_pending_ = false;
				}
				if (clear_output)
					publish_clear();
				reset_playback_navigation_state();
				if (path.empty()) {
					history_collection_active_ = false;
					continue;
				}

				try {
					play(path, generation);
				} catch (const std::exception &error) {
					blog(LOG_ERROR, "[OBS Sport Replay Player] %s: %s", path.c_str(), error.what());
				}
			}
		} catch (const std::exception &error) {
			blog(LOG_ERROR, "[OBS Sport Replay Player] Frame worker failed: %s", error.what());
		} catch (...) {
			blog(LOG_ERROR, "[OBS Sport Replay Player] Frame worker failed with an unknown exception");
		}
	}

	obs_source_t *source_;
	mutable std::mutex mutex_;
	std::mutex publication_mutex_;
	std::condition_variable changed_;
	std::string path_;
	std::string loaded_path_;
	std::shared_ptr<replaycore::CancellationToken> active_token_;
	uint64_t active_token_generation_ = 0;
	std::array<Command, 128> commands_{};
	size_t command_head_ = 0;
	size_t command_count_ = 0;
	bool clear_history_pending_ = false;
	int base_speed_ = 100;
	bool dynamic_speed_enabled_ = false;
	std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> dynamic_events_{};
	bool frame_history_enabled_ = true;
	int frame_history_memory_mb_ = DefaultHistoryMemoryMb;
	bool frame_history_enabled_active_ = true;
	bool history_collection_active_ = false;
	size_t history_budget_bytes_ = static_cast<size_t>(DefaultHistoryMemoryMb) * 1024u * 1024u;
	std::deque<StoredFrame> history_;
	size_t history_used_bytes_ = 0;
	// Navigation invariants: IDs refer only to retained entries, the cursor points to
	// the newest retained entry during forward playback, and logical positions are PTS.
	// IDs are stable across front eviction; no pointer or iterator is retained.
	uint64_t next_frame_sequence_ = 1;
	std::optional<CommandType> pending_navigation_command_;
	bool pending_instant_jump_ = false;
	std::optional<uint64_t> displayed_frame_id_;
	std::optional<uint64_t> navigation_cursor_id_;
	std::optional<uint64_t> newest_retained_frame_id_;
	std::optional<uint64_t> decoder_frontier_id_;
	std::optional<double> displayed_pts_;
	std::optional<double> displayed_duration_;
	std::optional<double> logical_video_position_pts_;
	std::optional<double> decoder_frontier_pts_;
	std::optional<double> first_media_pts_;
	std::optional<double> media_duration_seconds_;
	std::optional<double> media_position_seconds_;
	enum obs_media_state media_state_ = OBS_MEDIA_STATE_NONE;
	bool media_ended_signal_emitted_ = false;
	bool active_dynamic_enabled_ = false;
	std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> active_dynamic_events_{};
	std::array<ScheduledEvent, REPLAY_FRAME_WORKER_EVENT_COUNT> scheduled_events_{};
	size_t scheduled_count_ = 0;
	size_t next_event_index_ = 0;
	bool dynamic_event_applied_ = false;
	bool schedule_initialized_ = false;
	uint64_t file_generation_ = 0;
	uint64_t generation_ = 0;
	bool clear_output_pending_ = false;
	uint64_t last_output_timestamp_ = 0;
	bool stopping_ = false;
	bool loop_playback_ = false;
	bool clear_at_eof_ = true;
	std::thread thread_;
};
}

extern "C" int64_t replay_frame_worker_media_get_duration(void *worker)
{
	try {
		return static_cast<FrameWorker *>(worker)->media_get_duration();
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not read media duration: %s", error.what());
		return 0;
	}
}

extern "C" int64_t replay_frame_worker_media_get_time(void *worker)
{
	try {
		return static_cast<FrameWorker *>(worker)->media_get_time();
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not read media position: %s", error.what());
		return 0;
	}
}

extern "C" enum obs_media_state replay_frame_worker_media_get_state(void *worker)
{
	try {
		return static_cast<FrameWorker *>(worker)->media_get_state();
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not read media state: %s", error.what());
		return OBS_MEDIA_STATE_NONE;
	}
}

extern "C" void replay_frame_worker_configure(
	void *worker, bool loop_playback, bool clear_at_eof, bool dynamic_speed_enabled,
	const replay_frame_worker_event events[REPLAY_FRAME_WORKER_EVENT_COUNT],
	bool frame_history_enabled, int frame_history_memory_mb)
{
	try {
		std::array<replay_frame_worker_event, REPLAY_FRAME_WORKER_EVENT_COUNT> event_copy{};
		std::copy(events, events + REPLAY_FRAME_WORKER_EVENT_COUNT, event_copy.begin());
		static_cast<FrameWorker *>(worker)->configure(loop_playback, clear_at_eof, dynamic_speed_enabled, event_copy,
			frame_history_enabled, frame_history_memory_mb);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not configure playback lifecycle: %s", error.what());
	}
}

extern "C" bool replay_frame_worker_copy_loaded_path(void *worker, char *buffer, size_t buffer_size)
{
	try {
		return static_cast<FrameWorker *>(worker)->copy_loaded_path(buffer, buffer_size);
	} catch (const std::exception &error) {
		if (buffer && buffer_size != 0)
			buffer[0] = '\0';
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not read loaded file path: %s", error.what());
		return false;
	}
}

extern "C" void *replay_frame_worker_create(obs_source_t *source)
{
	try {
		return new FrameWorker(source);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not start frame worker: %s", error.what());
		return nullptr;
	}
}

extern "C" void replay_frame_worker_update(void *worker, const char *path)
{
	try {
		static_cast<FrameWorker *>(worker)->update(path);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not update file path: %s", error.what());
	}
}

extern "C" void replay_frame_worker_clear_history(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::ClearHistory);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue frame history cleanup: %s", error.what());
	}
}

extern "C" void replay_frame_worker_set_speed(void *worker, int percent)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::SetSpeed, percent);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue speed command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_change_speed(void *worker, int delta)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::ChangeSpeed, delta);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue speed command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_toggle_pause(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::TogglePause);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue pause command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_next_frame(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::NextFrame);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue next-frame command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_previous_frame(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::PreviousFrame);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue previous-frame command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_jump_back_2s(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::JumpBack2s);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue instant-jump command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_restart(void *worker)
{
	try {
		static_cast<FrameWorker *>(worker)->enqueue(FrameWorker::CommandType::Restart);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not queue restart command: %s", error.what());
	}
}

extern "C" void replay_frame_worker_destroy(void *worker)
{
	delete static_cast<FrameWorker *>(worker);
}
