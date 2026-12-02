// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <obs.h>
#include <chiaki/session.h>
#include <chiaki/ffmpegdecoder.h>
#include <chiaki/opusdecoder.h>

#include <atomic>
#include <cstdint>

class Media {
public:
	~Media();
	bool start(obs_source_t *source, ChiakiLog *log, ChiakiSession &session, bool hardware);
	void stop();

	std::atomic<unsigned> width{}, height{};
	std::atomic<uint64_t> received_bytes{}, received_frames{}, lost_frames{};
	std::atomic<bool> hardware_output{};

private:
	static bool video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user);
	static void frame_ready(ChiakiFfmpegDecoder *decoder, void *user);
	static void audio_format(uint32_t channels, uint32_t rate, void *user);
	static void audio_frame(int16_t *data, size_t samples, void *user);

	obs_source_t *source_{};
	ChiakiFfmpegDecoder decoder_{};
	ChiakiOpusDecoder opus_{};
	bool initialized_{};
	uint32_t channels_{}, rate_{};
	uint64_t audio_origin_{}, audio_samples_{};
};
