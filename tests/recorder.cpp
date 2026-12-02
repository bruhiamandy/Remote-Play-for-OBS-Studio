// SPDX-License-Identifier: AGPL-3.0-only
#include "../src/recorder.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>

using namespace std::chrono_literals;

namespace {
using Container = std::unique_ptr<AVFormatContext, void (*)(AVFormatContext *)>;
using Packet = std::unique_ptr<AVPacket, void (*)(AVPacket *)>;
using Frame = std::unique_ptr<AVFrame, void (*)(AVFrame *)>;
using Decoder = std::unique_ptr<AVCodecContext, void (*)(AVCodecContext *)>;

Container open(const char *path)
{
	AVFormatContext *file = nullptr;
	if (avformat_open_input(&file, path, nullptr, nullptr) >= 0 && avformat_find_stream_info(file, nullptr) < 0)
		avformat_close_input(&file);
	return {file, [](AVFormatContext *ptr) { avformat_close_input(&ptr); }};
}

Packet packet()
{
	return {av_packet_alloc(), [](AVPacket *ptr) { av_packet_free(&ptr); }};
}

bool wait_for(Recorder &recorder, const std::string &state)
{
	for (int i = 0; i < 200; ++i) {
		if (recorder.status() == state)
			return true;
		std::this_thread::sleep_for(10ms);
	}
	std::printf("Expected '%s', got '%s'\n", state.c_str(), recorder.status().c_str());
	return false;
}

bool play(const std::filesystem::path &path)
{
	auto file = open(path.string().c_str());
	if (!file)
		return false;
	const int video = av_find_best_stream(file.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
	const int audio = av_find_best_stream(file.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
	if (video < 0 || audio < 0 || file->streams[audio]->codecpar->codec_id != AV_CODEC_ID_OPUS)
		return false;

	auto *params = file->streams[video]->codecpar;
	if ((params->codec_id != AV_CODEC_ID_H264 && params->codec_id != AV_CODEC_ID_HEVC) ||
	    params->width != 320 || params->height != 180)
		return false;
	const auto *codec = avcodec_find_decoder(params->codec_id);
	Decoder decoder(avcodec_alloc_context3(codec), [](AVCodecContext *ptr) { avcodec_free_context(&ptr); });
	if (!decoder || avcodec_parameters_to_context(decoder.get(), params) < 0 ||
	    avcodec_open2(decoder.get(), codec, nullptr) < 0)
		return false;

	auto input = packet();
	Frame frame(av_frame_alloc(), [](AVFrame *ptr) { av_frame_free(&ptr); });
	bool starts_with_key = false;
	unsigned images = 0, audio_packets = 0;
	auto decode = [&] {
		while (avcodec_receive_frame(decoder.get(), frame.get()) == 0) {
			if (frame->width == 320 && frame->height == 180 && !frame->decode_error_flags)
				++images;
			av_frame_unref(frame.get());
		}
	};

	while (av_read_frame(file.get(), input.get()) == 0) {
		if (input->stream_index == video) {
			if (!starts_with_key && !(input->flags & AV_PKT_FLAG_KEY))
				return false;
			starts_with_key = true;
			if (avcodec_send_packet(decoder.get(), input.get()) < 0)
				return false;
			decode();
		} else if (input->stream_index == audio) {
			++audio_packets;
		}
		av_packet_unref(input.get());
	}
	avcodec_send_packet(decoder.get(), nullptr);
	decode();
	std::printf("%s: %u decoded video frames, %u copied Opus packets\n", path.filename().string().c_str(), images, audio_packets);
	return starts_with_key && images > 20 && audio_packets > 20;
}

bool feed(Recorder &recorder, const char *video_path, const char *audio_path, uint64_t stamp)
{
	auto video = open(video_path);
	auto audio = open(audio_path);
	if (!video || !audio)
		return false;
	const auto *format = video->streams[0]->codecpar;
	auto compressed = packet();
	auto opus = packet();

	recorder.begin_stream(format->codec_id == AV_CODEC_ID_HEVC ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264, 50);
	recorder.video_format(format->width, format->height);
	recorder.audio_format(48000, 2, 960);
	recorder.video(format->extradata, format->extradata_size, stamp, false);

	while (av_read_frame(video.get(), compressed.get()) == 0) {
		recorder.video(compressed->data, compressed->size, stamp, false);
		av_packet_unref(compressed.get());
		if (av_read_frame(audio.get(), opus.get()) == 0) {
			recorder.audio(opus->data, opus->size, stamp);
			av_packet_unref(opus.get());
		}
		stamp += 20'000'000;
	}
	recorder.end_stream();
	return true;
}
}

int main(int argc, char **argv)
{
	if (argc != 4)
		return 1;
	auto dir = std::filesystem::absolute(argv[3]);
	std::filesystem::create_directories(dir);
	Recorder recorder;
	if (!recorder.start((dir / "missing-folder").string()) || !wait_for(recorder, "Original recording folder is unavailable"))
		return 2;
	if (!recorder.start(dir.string()) || !feed(recorder, argv[1], argv[2], 1'000'000'000) ||
	    !feed(recorder, argv[1], argv[2], 3'000'000'000))
		return 3;
	recorder.stop();
	if (!wait_for(recorder, "Original recording finished"))
		return 4;
	size_t files = 0;
	for (const auto &clip : std::filesystem::directory_iterator(dir)) {
		if (clip.path().extension() == ".mkv") {
			if (!play(clip.path()))
				return 5;
			++files;
		}
	}
	return files == 2 ? 0 : 6;
}
