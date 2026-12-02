// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <chiaki/common.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class Recorder {
public:
	Recorder();
	~Recorder();

	bool start(std::string path);
	void stop();
	bool active();
	bool needs_keyframe();
	std::string status();

	void begin_stream(ChiakiCodec codec, unsigned fps);
	void end_stream();
	void video_format(unsigned width, unsigned height);
	void audio_format(unsigned rate, unsigned channels, unsigned samples);
	void video(const uint8_t *data, size_t size, uint64_t stamp, bool damaged);
	void audio(const uint8_t *data, size_t size, uint64_t stamp);
	void discontinuity();

private:
	struct Format {
		ChiakiCodec codec{};
		unsigned fps{}, width{}, height{};
		unsigned rate{}, channels{}, samples{};
		std::vector<uint8_t> header;
	};
	enum class Kind { start, stop, cut, video, audio };
	struct Event {
		explicit Event(Kind type = Kind::stop) : kind(type) {}
		Kind kind;
		std::vector<uint8_t> bytes;
		std::string directory;
		Format format;
		uint64_t stamp{};
		bool key{};
	};

	void run();
	void enqueue(Event event);
	void cut();
	void fail(std::string message);

	std::mutex mutex_;
	std::condition_variable ready_;
	std::deque<Event> queue_;
	Format format_;
	bool accepting_{}, finalizing_{}, closing_{}, waiting_{};
	size_t queued_bytes_{};
	std::string status_;
	std::thread worker_;
};
