// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <obs.h>
#include <chiaki/session.h>
#include <chiaki/ffmpegdecoder.h>
#include <chiaki/opusdecoder.h>
#include "vsr.hpp"
#include "recorder.hpp"

#include <atomic>
#include <array>
#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <thread>

class Media {
public:
	~Media();
	bool start(obs_source_t *source, ChiakiLog *log, ChiakiSession &session, bool hardware);
	void stop();
	void set_vsr(unsigned height, unsigned quality);

	std::atomic<unsigned> width{}, height{}, output_width{}, output_height{};
	std::atomic<uint64_t> received_bytes{}, received_frames{}, lost_frames{};
	std::atomic<bool> hardware_output{};
	std::atomic<VsrState> enhancement{VsrState::off};
	std::atomic<uint64_t> presentation_drops{}, processing_us{}, queue_us{};
	std::atomic<uint64_t> damaged_frames{}, fec_failures{};
	std::atomic<bool> waiting_for_key{};
	Recorder recorder;

private:
	static bool video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user);
	static void frame_ready(ChiakiFfmpegDecoder *decoder, void *user);
	static void opus_header(ChiakiAudioHeader *header, void *user);
	static void opus_packet(uint8_t *data, size_t size, void *user);
	static void audio_format(uint32_t channels, uint32_t rate, void *user);
	static void audio_frame(int16_t *data, size_t samples, void *user);

	void present();
	void submit(AVFrame *frame, uint64_t stamp, Vsr &vsr, unsigned &last_mode);

	std::atomic<unsigned> vsr_mode_{};
	std::atomic<unsigned> vsr_quality_{2};
	std::mutex presentation_mutex_;
	std::condition_variable presentation_ready_;
	std::thread presentation_;
	AVFrame *latest_{};
	uint64_t latest_stamp_{};
	uint64_t latest_ready_{};
	bool presenting_{};

	obs_source_t *source_{};
	ChiakiFfmpegDecoder decoder_{};
	ChiakiOpusDecoder opus_{};
	ChiakiAudioSink opus_sink_{};
	const uint8_t *encoded_audio_{};
	size_t encoded_audio_size_{};
	bool initialized_{};
	uint32_t channels_{}, rate_{};
	uint64_t audio_origin_{}, audio_samples_{};
	struct PacketStamp {
		int64_t pts{AV_NOPTS_VALUE};
		uint64_t arrival{};
	};
	std::array<PacketStamp, 64> packet_stamps_{};
	size_t next_packet_stamp_{};
	uint64_t video_arrival_{};
};
