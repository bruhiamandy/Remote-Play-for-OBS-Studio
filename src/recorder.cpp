// SPDX-License-Identifier: AGPL-3.0-only
#include "recorder.hpp"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>

namespace {
constexpr size_t max_queued_bytes = 16 * 1024 * 1024;
constexpr size_t max_queued_events = 256;

struct NalUnits {
	bool picture{};
	bool headers{};
	bool key{};
};

NalUnits inspect(const uint8_t *data, size_t size, bool hevc)
{
	NalUnits result;
	for (size_t i = 0; i + 3 < size; ++i) {
		if (data[i] || data[i + 1] || data[i + 2] != 1)
			continue;
		const unsigned type = hevc ? (data[i + 3] >> 1) & 63 : data[i + 3] & 31;
		result.picture |= hevc ? type < 32 : type >= 1 && type <= 5;
		result.headers |= hevc ? type >= 32 && type <= 34 : type == 7 || type == 8;
		result.key |= hevc ? type == 19 || type == 20 : type == 5;
	}
	return result;
}

bool extradata(AVCodecParameters *codec, const uint8_t *data, size_t size)
{
	codec->extradata = static_cast<uint8_t *>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
	if (!codec->extradata)
		return false;
	std::memcpy(codec->extradata, data, size);
	codec->extradata_size = static_cast<int>(size);
	return true;
}

struct Matroska {
	AVFormatContext *file{};
	AVStream *video{}, *audio{};
	uint64_t origin{};
	int64_t video_pts{-1}, audio_pts{-1};
	unsigned fps{}, audio_samples{}, rate{};
	bool written{};

	~Matroska() { close(); }

	bool close()
	{
		if (!file)
			return true;
		const int trailer = written ? av_write_trailer(file) : 0;
		const int io = file->pb ? avio_closep(&file->pb) : 0;
		avformat_free_context(file);
		file = nullptr;
		video = audio = nullptr;
		video_pts = audio_pts = -1;
		written = false;
		return trailer >= 0 && io >= 0;
	}

	bool open(const std::string &path, const uint8_t *header, size_t size, AVCodecID codec,
		  unsigned width, unsigned height, unsigned frame_rate,
		  unsigned channels, unsigned sample_rate, unsigned samples, uint64_t timestamp)
	{
		if (avformat_alloc_output_context2(&file, nullptr, "matroska", path.c_str()) < 0)
			return false;
		video = avformat_new_stream(file, nullptr);
		if (!video)
			return false;
		video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
		video->codecpar->codec_id = codec;
		video->codecpar->width = width;
		video->codecpar->height = height;
		video->avg_frame_rate = {static_cast<int>(frame_rate), 1};
		video->time_base = {1, 1000};
		if (!extradata(video->codecpar, header, size))
			return false;

		if (channels && sample_rate && samples) {
			audio = avformat_new_stream(file, nullptr);
			if (!audio)
				return false;
			audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
			audio->codecpar->codec_id = AV_CODEC_ID_OPUS;
			audio->codecpar->sample_rate = sample_rate;
			av_channel_layout_default(&audio->codecpar->ch_layout, channels);
			audio->time_base = {1, 1000};
			// Start at a reconstructed Opus packet in an ongoing stream. There is no encoder pre-skip.
			uint8_t opus[19] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, static_cast<uint8_t>(channels)};
			AV_WL32(opus + 12, sample_rate);
			if (!extradata(audio->codecpar, opus, sizeof(opus)))
				return false;
		}

		fps = frame_rate;
		audio_samples = samples;
		rate = sample_rate;
		origin = timestamp;
		written = avio_open(&file->pb, path.c_str(), AVIO_FLAG_WRITE) >= 0 &&
			  avformat_write_header(file, nullptr) >= 0;
		return written;
	}

	bool packet(const std::vector<uint8_t> &bytes, uint64_t stamp, bool is_video, bool key)
	{
		auto *stream = is_video ? video : audio;
		if (!stream || stamp < origin)
			return true;
		auto &previous = is_video ? video_pts : audio_pts;
		std::unique_ptr<AVPacket, void (*)(AVPacket *)> packet(av_packet_alloc(),
			[](AVPacket *ptr) { av_packet_free(&ptr); });
		if (!packet || av_new_packet(packet.get(), static_cast<int>(bytes.size())) < 0)
			return false;
		std::memcpy(packet->data, bytes.data(), bytes.size());
		packet->stream_index = stream->index;
		const auto pts = av_rescale_q(static_cast<int64_t>(stamp - origin), {1, 1'000'000'000}, stream->time_base);
		packet->pts = packet->dts = previous = std::max<int64_t>(previous + 1, pts);
		packet->duration = is_video ? av_rescale_q(1, {1, static_cast<int>(fps)}, stream->time_base)
					    : av_rescale_q(audio_samples, {1, static_cast<int>(rate)}, stream->time_base);
		if (key || !is_video)
			packet->flags |= AV_PKT_FLAG_KEY;
		return av_interleaved_write_frame(file, packet.get()) >= 0 && file->pb->error >= 0;
	}
};

std::string clip_path(const std::string &directory)
{
	const auto now = std::chrono::system_clock::now().time_since_epoch().count();
	const auto path = std::filesystem::path(std::u8string(directory.begin(), directory.end())) / ("RemotePlay-" + std::to_string(now) + ".mkv");
	const auto utf8 = path.u8string();
	return {utf8.begin(), utf8.end()};
}
}

Recorder::Recorder() : worker_(&Recorder::run, this) {}

Recorder::~Recorder()
{
	stop();
	{
		std::lock_guard lock(mutex_);
		closing_ = true;
	}
	ready_.notify_one();
	worker_.join();
}

void Recorder::enqueue(Event event)
{
	queue_.push_back(std::move(event));
	ready_.notify_one();
}

bool Recorder::start(std::string directory)
{
	std::lock_guard lock(mutex_);
	if (accepting_ || finalizing_)
		return false;
	if (directory.empty()) {
		status_ = "Select an original recording folder.";
		return false;
	}
	accepting_ = waiting_ = true;
	status_ = "Original recording waiting for a keyframe";
	Event event(Kind::start);
	event.directory = std::move(directory);
	enqueue(std::move(event));
	return true;
}

void Recorder::stop()
{
	std::lock_guard lock(mutex_);
	if (!accepting_)
		return;
	accepting_ = false;
	finalizing_ = true;
	status_ = "Finalizing original recording";
	enqueue(Event(Kind::stop));
}

bool Recorder::active()
{
	std::lock_guard lock(mutex_);
	return accepting_;
}

bool Recorder::needs_keyframe()
{
	std::lock_guard lock(mutex_);
	return accepting_ && waiting_;
}

std::string Recorder::status()
{
	std::lock_guard lock(mutex_);
	return status_;
}

void Recorder::cut()
{
	if (accepting_ && !waiting_) {
		waiting_ = true;
		enqueue(Event(Kind::cut));
	}
}

void Recorder::discontinuity()
{
	std::lock_guard lock(mutex_);
	cut();
}

void Recorder::begin_stream(ChiakiCodec codec, unsigned fps)
{
	std::lock_guard lock(mutex_);
	cut();
	format_ = {};
	format_.codec = codec;
	format_.fps = std::clamp(fps, 1u, 60u);
}

void Recorder::end_stream()
{
	std::lock_guard lock(mutex_);
	cut();
	format_ = {};
}

void Recorder::video_format(unsigned width, unsigned height)
{
	std::lock_guard lock(mutex_);
	if (format_.width != width || format_.height != height)
		cut();
	format_.width = width;
	format_.height = height;
}

void Recorder::audio_format(unsigned rate, unsigned channels, unsigned samples)
{
	std::lock_guard lock(mutex_);
	if (format_.rate != rate || format_.channels != channels || format_.samples != samples)
		cut();
	format_.rate = rate == 48000 && (channels == 1 || channels == 2) ? rate : 0;
	format_.channels = channels;
	format_.samples = samples;
}

void Recorder::video(const uint8_t *data, size_t size, uint64_t stamp, bool damaged)
{
	std::lock_guard lock(mutex_);
	if (!size || size > max_queued_bytes)
		return;
	const auto nals = inspect(data, size, format_.codec != CHIAKI_CODEC_H264);
	if (nals.headers && !nals.picture && size <= 64 * 1024) {
		if (format_.header.size() != size || !std::equal(format_.header.begin(), format_.header.end(), data)) {
			cut();
			format_.header.assign(data, data + size);
		}
	}
	if (!accepting_ || !nals.picture)
		return;
	if (damaged) {
		cut();
		return;
	}
	if (waiting_ && (!nals.key || format_.header.empty() || !format_.width || !format_.height))
		return;

	Event event(Kind::video);
	event.stamp = stamp;
	event.key = nals.key;
	if (waiting_) {
		event.format = format_;
		waiting_ = false;
	}
	if (size > max_queued_bytes - queued_bytes_ || queue_.size() >= max_queued_events) {
		accepting_ = false;
		finalizing_ = true;
		status_ = "Original recording stopped because storage could not keep up";
		enqueue(Event(Kind::stop));
		return;
	}
	event.bytes.assign(data, data + size);
	queued_bytes_ += size;
	enqueue(std::move(event));
}

void Recorder::audio(const uint8_t *data, size_t size, uint64_t stamp)
{
	std::lock_guard lock(mutex_);
	if (!accepting_ || waiting_ || !format_.rate || !size || size > 4096)
		return;
	if (size > max_queued_bytes - queued_bytes_ || queue_.size() >= max_queued_events) {
		accepting_ = false;
		finalizing_ = true;
		status_ = "Original recording stopped because storage could not keep up";
		enqueue(Event(Kind::stop));
		return;
	}
	Event event(Kind::audio);
	event.bytes.assign(data, data + size);
	event.stamp = stamp;
	queued_bytes_ += size;
	enqueue(std::move(event));
}

void Recorder::fail(std::string message)
{
	std::lock_guard lock(mutex_);
	accepting_ = finalizing_ = false;
	queue_.clear();
	queued_bytes_ = 0;
	status_ = std::move(message);
}

void Recorder::run()
{
	Matroska output;
	std::string directory;
	for (;;) {
		Event event{};
		{
			std::unique_lock lock(mutex_);
			ready_.wait(lock, [&] { return closing_ || !queue_.empty(); });
			if (queue_.empty())
				return;
			event = std::move(queue_.front());
			queue_.pop_front();
			queued_bytes_ -= event.bytes.size();
		}
		try {
			if (event.kind == Kind::start) {
				const auto path = std::filesystem::path(std::u8string(event.directory.begin(), event.directory.end()));
				if (!path.is_absolute() || !std::filesystem::is_directory(path)) {
					fail("Original recording folder is unavailable");
					continue;
				}
				directory = std::move(event.directory);
			} else if (event.kind == Kind::stop || event.kind == Kind::cut) {
				if (!output.close()) {
					fail("Original recording finalization failed");
					continue;
				}
				std::lock_guard lock(mutex_);
				if (event.kind == Kind::stop) {
					finalizing_ = false;
					if (status_ == "Finalizing original recording")
						status_ = "Original recording finished";
				} else if (accepting_) {
					status_ = "Original recording waiting for a keyframe after a stream change";
				}
			} else {
				if (event.key && !event.format.header.empty()) {
					const auto &f = event.format;
					const auto codec = f.codec == CHIAKI_CODEC_H264 ? AV_CODEC_ID_H264 : AV_CODEC_ID_HEVC;
					if (!output.open(clip_path(directory), f.header.data(), f.header.size(), codec, f.width,
							 f.height, f.fps, f.channels, f.rate, f.samples, event.stamp)) {
						output.close();
						fail("Could not open original MKV for writing");
						continue;
					}
					std::lock_guard lock(mutex_);
					if (accepting_)
						status_ = "Original recording active";
				}
				if (output.written && !output.packet(event.bytes, event.stamp, event.kind == Kind::video, event.key)) {
					output.close();
					fail("Original MKV write failed");
				}
			}
		} catch (...) {
			output.close();
			fail("Original recording could not access the selected folder");
		}
	}
}
