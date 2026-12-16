#include "replay-frame-worker.h"
#include "VideoDecoder.h"

#include <util/platform.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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

bool decode_first_frame(const std::string &path, Image &image, std::string &error)
{
	const auto local_path = std::filesystem::u8path(path);
	std::error_code ec;
	if (!local_path.is_absolute() || local_path.root_name().native().size() != 2 ||
		!std::filesystem::is_regular_file(local_path, ec)) {
		error = ec ? "Cannot access local file: " + ec.message() : "Select an existing local file";
		return false;
	}

	replaycore::VideoDecoder decoder;
	if (!decoder.openFile(path)) {
		error = decoder.lastError();
		return false;
	}
	const AVFrame *frame = nullptr;
	for (;;) {
		const auto result = decoder.readNextFrame();
		if (result != replaycore::VideoDecoder::ReadResult::Frame) {
			error = result == replaycore::VideoDecoder::ReadResult::Error ? decoder.lastError() : "Video contains no valid frames";
			return false;
		}
		frame = decoder.frame();
		if (!frame) {
			error = "Decoder returned a missing frame";
			return false;
		}
		if (!(frame->flags & (AV_FRAME_FLAG_CORRUPT | AV_FRAME_FLAG_DISCARD)))
			break;
	}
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
	std::unique_ptr<SwsContext, decltype(&sws_freeContext)> scaler(
		sws_getContext(frame->width, frame->height, format, frame->width, frame->height,
				   AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr), sws_freeContext);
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
			if (next == path_)
				return;
			path_ = std::move(next);
			++generation_;
			obs_source_output_video(source_, nullptr);
		}
		changed_.notify_one();
	}

private:
	void run() noexcept
	{
		try {
			uint64_t handled = 0;
			for (;;) {
				std::string path;
				uint64_t generation;
				{
					std::unique_lock lock(mutex_);
					changed_.wait(lock, [&] { return stopping_ || generation_ != handled; });
					if (stopping_)
						return;
					generation = generation_;
					handled = generation;
					path = path_;
				}
				if (path.empty())
					continue;

				Image image;
				std::string error;
				bool success = false;
				try {
					success = decode_first_frame(path, image, error);
				} catch (const std::exception &exception) {
					error = exception.what();
				}
				std::lock_guard lock(mutex_);
				if (stopping_ || generation != generation_)
					continue;
				if (!success) {
					blog(LOG_WARNING, "[Pokoto Replay Player] %s: %s", path.c_str(), error.c_str());
					continue;
				}
				obs_source_frame frame = {};
				frame.data[0] = image.pixels.data();
				frame.linesize[0] = static_cast<uint32_t>(image.stride);
				frame.width = static_cast<uint32_t>(image.width);
				frame.height = static_cast<uint32_t>(image.height);
				frame.timestamp = os_gettime_ns();
				frame.format = VIDEO_FORMAT_RGBA;
				frame.full_range = true;
				obs_source_output_video(source_, &frame);
			}
		} catch (const std::exception &error) {
			blog(LOG_ERROR, "[Pokoto Replay Player] Frame worker failed: %s", error.what());
		} catch (...) {
			blog(LOG_ERROR, "[Pokoto Replay Player] Frame worker failed with an unknown exception");
		}
	}

	obs_source_t *source_;
	std::mutex mutex_;
	std::condition_variable changed_;
	std::string path_;
	uint64_t generation_ = 0;
	bool stopping_ = false;
	std::thread thread_;
};
}

extern "C" void *replay_frame_worker_create(obs_source_t *source)
{
	try {
		return new FrameWorker(source);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[Pokoto Replay Player] Could not start frame worker: %s", error.what());
		return nullptr;
	}
}

extern "C" void replay_frame_worker_update(void *worker, const char *path)
{
	try {
		static_cast<FrameWorker *>(worker)->update(path);
	} catch (const std::exception &error) {
		blog(LOG_ERROR, "[Pokoto Replay Player] Could not update file path: %s", error.what());
	}
}

extern "C" void replay_frame_worker_destroy(void *worker)
{
	delete static_cast<FrameWorker *>(worker);
}
