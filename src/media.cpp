// SPDX-License-Identifier: AGPL-3.0-only
#include "media.hpp"

#include <util/platform.h>
extern "C" {
#include <libavutil/hwcontext.h>
}

Media::~Media()
{
	stop();
}

bool Media::start(obs_source_t *source, ChiakiLog *log, ChiakiSession &session, bool hardware)
{
	source_ = source;
	const auto &profile = session.connect_info.video_profile;
	auto setup = [&](const char *device) {
		return chiaki_ffmpeg_decoder_init(&decoder_, log, profile.codec, profile.max_fps, device,
						 nullptr, frame_ready, this) == CHIAKI_ERR_SUCCESS;
	};
	if (!(hardware && setup("d3d11va")) && !setup(nullptr))
		return false;
	decoder_.codec_context->flags |= AV_CODEC_FLAG_LOW_DELAY;
	chiaki_opus_decoder_init(&opus_, log);
	chiaki_opus_decoder_set_cb(&opus_, audio_format, audio_frame, this);
	ChiakiAudioSink sink{};
	chiaki_opus_decoder_get_sink(&opus_, &sink);
	chiaki_session_set_audio_sink(&session, &sink);
	chiaki_session_set_video_sample_cb(&session, video, this);
	width = height = 0;
	received_bytes = received_frames = lost_frames = 0;
	hardware_output = false;
	channels_ = rate_ = 0;
	audio_origin_ = audio_samples_ = 0;
	initialized_ = true;
	return true;
}

void Media::stop()
{
	if (!initialized_)
		return;
	chiaki_opus_decoder_fini(&opus_);
	chiaki_ffmpeg_decoder_fini(&decoder_);
	initialized_ = false;
}

bool Media::video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user)
{
	auto &media = *static_cast<Media *>(user);
	media.received_bytes += size;
	if (lost > 0)
		media.lost_frames += static_cast<uint64_t>(lost);
	return chiaki_ffmpeg_decoder_video_sample_cb(data, size, lost, recovered, &media.decoder_);
}

void Media::frame_ready(ChiakiFfmpegDecoder *decoder, void *user)
{
	auto &media = *static_cast<Media *>(user);
	int32_t frames_lost = 0;
	auto result = chiaki_ffmpeg_decoder_pull_frame(decoder, &frames_lost);
	AVFrame *frame = result.frame;
	if (!frame)
		return;
	const bool hardware = frame->format == AV_PIX_FMT_D3D11;
	if (hardware) {
		AVFrame *download = av_frame_alloc();
		if (!download || av_hwframe_transfer_data(download, frame, 0) < 0 ||
		    av_frame_copy_props(download, frame) < 0) {
			av_frame_free(&download);
			av_frame_free(&frame);
			++media.lost_frames;
			return;
		}
		av_frame_free(&frame);
		frame = download;
	}

	obs_source_frame output{};
	switch (frame->format) {
	case AV_PIX_FMT_NV12:
		output.format = VIDEO_FORMAT_NV12;
		break;
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		output.format = VIDEO_FORMAT_I420;
		break;
	default:
		av_frame_free(&frame);
		++media.lost_frames;
		return;
	}
	if (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67) {
		av_frame_free(&frame);
		++media.lost_frames;
		return;
	}

	const auto space = frame->colorspace == AVCOL_SPC_SMPTE170M || frame->colorspace == AVCOL_SPC_BT470BG
		? VIDEO_CS_601 : VIDEO_CS_709;
	output.full_range = frame->color_range == AVCOL_RANGE_JPEG || frame->format == AV_PIX_FMT_YUVJ420P;
	output.trc = VIDEO_TRC_DEFAULT;
	video_format_get_parameters_for_format(space, output.full_range ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL,
					       output.format, output.color_matrix, output.color_range_min,
					       output.color_range_max);
	for (int plane = 0; plane < (output.format == VIDEO_FORMAT_NV12 ? 2 : 3); ++plane) {
		output.data[plane] = frame->data[plane];
		output.linesize[plane] = frame->linesize[plane];
	}

	output.width = frame->width;
	output.height = frame->height;
	output.timestamp = os_gettime_ns();
	media.width = output.width;
	media.height = output.height;
	media.hardware_output = hardware;
	++media.received_frames;
	obs_source_output_video(media.source_, &output);
	av_frame_free(&frame);
}

void Media::audio_format(uint32_t channels, uint32_t rate, void *user)
{
	auto &media = *static_cast<Media *>(user);
	media.channels_ = channels;
	media.rate_ = rate;
	media.audio_origin_ = media.audio_samples_ = 0;
}

void Media::audio_frame(int16_t *data, size_t samples, void *user)
{
	auto &media = *static_cast<Media *>(user);
	if (!media.rate_ || (media.channels_ != 1 && media.channels_ != 2))
		return;
	const uint64_t now = os_gettime_ns();
	const uint64_t elapsed = media.audio_samples_ * 1'000'000'000 / media.rate_;
	uint64_t stamp = media.audio_origin_ + elapsed;
	// Keep contiguous Opus frames on their sample clock. Re-anchor after long gaps.
	if (!media.audio_origin_ || now > stamp + 100'000'000 || stamp > now + 100'000'000) {
		media.audio_origin_ = now;
		media.audio_samples_ = 0;
		stamp = now;
	}
	media.audio_samples_ += samples;

	obs_source_audio output{};
	output.data[0] = reinterpret_cast<const uint8_t *>(data);
	output.frames = static_cast<uint32_t>(samples);
	output.speakers = media.channels_ == 2 ? SPEAKERS_STEREO : SPEAKERS_MONO;
	output.format = AUDIO_FORMAT_16BIT;
	output.samples_per_sec = media.rate_;
	output.timestamp = stamp;
	obs_source_output_audio(media.source_, &output);
}
