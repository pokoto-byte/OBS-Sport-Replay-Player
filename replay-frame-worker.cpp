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
#include <limits>
#include <memory>
#include <mutex>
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
	enum class CommandType { SetSpeed, ChangeSpeed, TogglePause, Restart };

	explicit FrameWorker(obs_source_t *source) : source_(source), thread_(&FrameWorker::run, this) {}
	~FrameWorker()
	{
		{
			std::lock_guard lock(mutex_);
			stopping_ = true;
		}
		changed_.notify_one();
		thread_.join();
	}

	void update(const char *path)
	{
		std::string next = path ? path : "";
		{
			std::lock_guard lock(mutex_);
			path_ = std::move(next);
			++file_generation_;
			++generation_;
			obs_source_output_video(source_, nullptr);
		}
		changed_.notify_one();
	}

	void configure(bool loop_playback, bool clear_at_eof)
	{
		{
			std::lock_guard lock(mutex_);
			loop_playback_ = loop_playback;
			clear_at_eof_ = clear_at_eof;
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
				blog(LOG_WARNING, "[OBS Sport Replay Player] Command queue is full; command rejected");
				return;
			}
			commands_[(command_head_ + command_count_) % commands_.size()] = {type, value, file_generation_};
			++command_count_;
		}
		changed_.notify_one();
	}

private:
	struct Command {
		CommandType type = CommandType::SetSpeed;
		int value = 0;
		uint64_t file_generation = 0;
	};

	bool apply_commands(replaycore::PlaybackController &clock, bool playing)
	{
		while (command_count_ != 0) {
			const auto command = commands_[command_head_];
			command_head_ = (command_head_ + 1) % commands_.size();
			--command_count_;
			switch (command.type) {
			case CommandType::SetSpeed:
				clock.setSpeed(command.value);
				base_speed_ = clock.speed();
				break;
			case CommandType::ChangeSpeed:
				clock.changeSpeed(command.value);
				break;
			case CommandType::TogglePause:
				if (playing && command.file_generation == file_generation_)
					clock.togglePause();
				break;
			case CommandType::Restart:
				if (command.file_generation == file_generation_) {
					if (path_.empty()) {
						blog(LOG_WARNING, "[OBS Sport Replay Player] Cannot restart without a selected file");
						break;
					}
					++generation_;
					obs_source_output_video(source_, nullptr);
					return true;
				}
				break;
			}
		}
		return false;
	}

	void play(const std::string &path, uint64_t generation)
	{
		const auto local_path = std::filesystem::u8path(path);
		std::error_code ec;
		if (!local_path.is_absolute() || local_path.root_name().native().size() != 2 ||
			!std::filesystem::is_regular_file(local_path, ec)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(),
				 ec ? ec.message().c_str() : "Select an existing local file");
			return;
		}

		replaycore::VideoDecoder decoder;
		if (!decoder.openFile(path)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), decoder.lastError().c_str());
			return;
		}
		replaycore::PlaybackController clock;
		{
			std::lock_guard lock(mutex_);
			clock.setSpeed(base_speed_);
		}
		Scaler scaler(nullptr, sws_freeContext);
		Image image;
		bool presented = false;
		for (;;) {
			{
				std::unique_lock lock(mutex_);
				for (;;) {
					if (stopping_ || generation != generation_ || apply_commands(clock, true))
						return;
					if (!clock.paused())
						break;
					changed_.wait(lock, [&] { return stopping_ || generation != generation_ || command_count_ != 0; });
				}
			}
			const auto result = decoder.readNextFrame();
			if (result != replaycore::VideoDecoder::ReadResult::Frame) {
				if (result == replaycore::VideoDecoder::ReadResult::Error)
					blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), decoder.lastError().c_str());
				else if (!presented)
					blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Video contains no valid frames", path.c_str());
				if (result == replaycore::VideoDecoder::ReadResult::EndOfFile) {
					std::lock_guard lock(mutex_);
					if (stopping_ || generation != generation_)
						return;
					if (loop_playback_ && presented) {
						++generation_;
					} else if (clear_at_eof_) {
						obs_source_output_video(source_, nullptr);
					}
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

			std::string error;
			if (!convert_frame(decoded, image, scaler, error)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: %s", path.c_str(), error.c_str());
				return;
			}
			const auto target = clock.scheduleFrame(decoder.frameTimestampSeconds());
			if (!target || !std::isfinite(*target)) {
			blog(LOG_WARNING, "[OBS Sport Replay Player] %s: Missing, invalid or decreasing frame timestamp", path.c_str());
				return;
			}

			std::unique_lock lock(mutex_);
			for (;;) {
				if (stopping_ || generation != generation_ || apply_commands(clock, true))
					return;
				const auto remaining = clock.secondsUntil(*target);
				if (!remaining) {
					changed_.wait(lock, [&] { return stopping_ || generation != generation_ || command_count_ != 0; });
					continue;
				}
				if (*remaining <= 0)
					break;
				changed_.wait_for(lock, std::chrono::duration<double>(std::min(*remaining, 1.0)));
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
			clock.framePresented(decoder.frameDurationSeconds());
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
				{
					std::unique_lock lock(mutex_);
					changed_.wait(lock, [&] { return stopping_ || generation_ != handled || command_count_ != 0; });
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
				}
				if (path.empty())
					continue;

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
	std::mutex mutex_;
	std::condition_variable changed_;
	std::string path_;
	std::array<Command, 128> commands_{};
	size_t command_head_ = 0;
	size_t command_count_ = 0;
	int base_speed_ = 100;
	uint64_t file_generation_ = 0;
	uint64_t generation_ = 0;
	uint64_t last_output_timestamp_ = 0;
	bool stopping_ = false;
	bool loop_playback_ = false;
	bool clear_at_eof_ = true;
	std::thread thread_;
};
}

extern "C" void replay_frame_worker_configure(void *worker, bool loop_playback, bool clear_at_eof)
{
	try {
		static_cast<FrameWorker *>(worker)->configure(loop_playback, clear_at_eof);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[OBS Sport Replay Player] Could not configure playback lifecycle: %s", error.what());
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
