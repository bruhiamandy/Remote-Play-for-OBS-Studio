// SPDX-License-Identifier: AGPL-3.0-only
#include "media.hpp"

#include <util/platform.h>
#include <algorithm>
#include <utility>
extern "C" {
#include <libavutil/hwcontext.h>
}

Media::~Media()
{
	stop();
}

bool Media::start(obs_source_t *source, ChiakiLog *log, ChiakiSession &session, bool hardware, bool frame_generation)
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
	width = height = output_width = output_height = 0;
	presentation_drops = processing_us = queue_us = 0;
	damaged_frames = fec_failures = 0;
	waiting_for_key = false;
	frame_generation_enabled = frame_generation;
	frame_generation_failed = false;
	generated_frames = 0;
	// OBS would discard one frame from each pair in unbuffered mode.
	if (frame_generation)
		obs_source_set_async_unbuffered(source, false);
	received_bytes = received_frames = lost_frames = 0;
	hardware_output = false;
	channels_ = rate_ = 0;
	audio_origin_ = audio_samples_ = 0;
	packet_stamps_ = {};
	next_packet_stamp_ = 0;
	video_arrival_ = 0;
	initialized_ = true;
	try {
		presenting_ = true;
		presentation_ = std::thread(&Media::present, this);
	} catch (...) {
		stop();
		return false;
	}
	return true;
}

void Media::stop()
{
	if (!initialized_)
		return;
	{
		std::lock_guard lock(presentation_mutex_);
		presenting_ = false;
		av_frame_free(&latest_);
	}
	presentation_ready_.notify_one();
	if (presentation_.joinable())
		presentation_.join();
	if (frame_generation_enabled.exchange(false))
		obs_source_set_async_unbuffered(source_, true);
	chiaki_opus_decoder_fini(&opus_);
	chiaki_ffmpeg_decoder_fini(&decoder_);
	initialized_ = false;
}

bool Media::video(uint8_t *data, size_t size, int32_t lost, bool recovered, void *user)
{
	auto &media = *static_cast<Media *>(user);
	media.video_arrival_ = os_gettime_ns();
	media.received_bytes += size;
	if (lost > 0) {
		media.lost_frames += static_cast<uint64_t>(lost);
		media.waiting_for_key = true;
	}
	const bool accepted = chiaki_ffmpeg_decoder_video_sample_cb(data, size, lost, recovered, &media.decoder_);
	if (!accepted) {
		++media.damaged_frames;
		media.waiting_for_key = true;
	}
	return accepted;
}

void Media::frame_ready(ChiakiFfmpegDecoder *decoder, void *user)
{
	auto &media = *static_cast<Media *>(user);
	// The pinned decoder reports a synthetic microsecond PTS for each submitted
	// packet. Preserve its arrival time through the decoder's reorder buffer.
	const auto duration = std::max<int64_t>(1, static_cast<int64_t>(decoder->synthetic_frame_duration_us + 0.5));
	const auto submitted_pts = decoder->synthetic_packet_pts - duration;
	media.packet_stamps_[media.next_packet_stamp_++ % media.packet_stamps_.size()] =
		{submitted_pts, media.video_arrival_};
	int32_t frames_lost = 0;
	auto result = chiaki_ffmpeg_decoder_pull_frame(decoder, &frames_lost);
	AVFrame *frame = result.frame;
	if (!frame)
		return;
	const bool corrupt = result.recovered || frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT);
	if (corrupt)
		media.waiting_for_key = true;
	if (corrupt || (media.waiting_for_key && !(frame->flags & AV_FRAME_FLAG_KEY))) {
		++media.damaged_frames;
		av_frame_free(&frame);
		return;
	}
	media.waiting_for_key = false;
	const auto pts = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
	const auto received = std::find_if(media.packet_stamps_.begin(), media.packet_stamps_.end(),
					   [pts](const auto &packet) { return packet.pts == pts && packet.arrival; });
	const auto stamp = received == media.packet_stamps_.end() ? media.video_arrival_ : received->arrival;
	{
		std::lock_guard lock(media.presentation_mutex_);
		if (media.latest_) {
			av_frame_free(&media.latest_);
			++media.presentation_drops;
		}
		media.latest_ = frame;
		media.latest_stamp_ = stamp;
		media.latest_ready_ = os_gettime_ns();
	}
	media.presentation_ready_.notify_one();
}

void Media::set_vsr(unsigned height, unsigned quality)
{
	vsr_quality_ = std::clamp(quality, 1u, 4u);
	height = height == 1080 || height == 1440 || height == 2160 ? height : 0;
	if (vsr_mode_.exchange(height) != height)
		enhancement = height ? VsrState::waiting : VsrState::off;
}

void Media::present()
{
	Vsr vsr;
	FrameGeneration framegen;
	unsigned last_mode = 0;
	for (;;) {
		AVFrame *frame = nullptr;
		uint64_t stamp = 0;
		uint64_t ready = 0;
		{
			std::unique_lock lock(presentation_mutex_);
			presentation_ready_.wait(lock, [&] { return !presenting_ || latest_; });
			if (!presenting_)
				return;
			frame = std::exchange(latest_, nullptr);
			stamp = latest_stamp_;
			ready = latest_ready_;
		}
		queue_us = (os_gettime_ns() - ready) / 1000;
		if (queue_us > 100'000) {
			++presentation_drops;
			av_frame_free(&frame);
			continue;
		}
		submit(frame, stamp, vsr, last_mode, framegen);
	}
}

void Media::submit(AVFrame *frame, uint64_t stamp, Vsr &vsr, unsigned &last_mode, FrameGeneration &framegen)
{
	const bool hardware = frame->format == AV_PIX_FMT_D3D11;
	if (hardware) {
		AVFrame *download = av_frame_alloc();
		if (!download || av_hwframe_transfer_data(download, frame, 0) < 0 ||
		    av_frame_copy_props(download, frame) < 0) {
			av_frame_free(&download);
			av_frame_free(&frame);
			++lost_frames;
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
		++lost_frames;
		return;
	}
	if (frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67) {
		av_frame_free(&frame);
		++lost_frames;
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
	output.timestamp = stamp;
	width = output.width;
	height = output.height;
	hardware_output = hardware;
	++received_frames;

	const unsigned mode = vsr_mode_;
	if (mode != last_mode) {
		const auto prior = enhancement.load();
		if (prior != VsrState::active && prior != VsrState::off && prior != VsrState::waiting)
			vsr.reset();
		enhancement = mode ? VsrState::waiting : VsrState::off;
		last_mode = mode;
	}

	const auto state = enhancement.load();
	if (mode && (state == VsrState::waiting || state == VsrState::active || state == VsrState::input_unsupported)) {
		const bool compatible = frame->width <= 1920 && frame->height <= 1080 &&
			frame->width * 9 == frame->height * 16 && (mode != 1080 || frame->height == 1080);
		if (compatible) {
			const unsigned target_width = mode * 16 / 9;
			const auto start = os_gettime_ns();
			const auto result = vsr.process(*frame, target_width, mode, vsr_quality_);
			processing_us = (os_gettime_ns() - start) / 1000;
			enhancement = result;
			if (result == VsrState::active) {
				output = {};
				output.format = VIDEO_FORMAT_RGBA;
				output.full_range = true;
				output.data[0] = const_cast<uint8_t *>(vsr.pixels());
				output.linesize[0] = target_width * 4;
				output.width = target_width;
				output.height = mode;
				output.timestamp = stamp;
			}
		} else {
			enhancement = VsrState::input_unsupported;
		}
	}
	output_width = output.width;
	output_height = output.height;
	if (frame_generation_enabled) {
		const auto discontinuities = presentation_drops.load() + damaged_frames.load() + lost_frames.load();
		if (framegen.submit(source_, output, *frame, discontinuities)) {
			generated_frames = framegen.generated();
			av_frame_free(&frame);
			return;
		}
		framegen.flush(source_);
		frame_generation_failed = true;
		frame_generation_enabled = false;
		obs_source_set_async_unbuffered(source_, true);
		blog(LOG_WARNING, "[obs-ps5-remoteplay] 2x Frame Generation failed; using original frames");
	}
	obs_source_output_video(source_, &output);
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
	const uint64_t duration = static_cast<uint64_t>(samples) * 1'000'000'000 / media.rate_;
	const uint64_t elapsed = media.audio_samples_ * 1'000'000'000 / media.rate_;
	uint64_t stamp = media.audio_origin_ + elapsed;
	// Chiaki v1.10.1 prefills three Opus frames, then delivers them as a burst.
	// Date its first frame two frame periods before the callback.
	if (!media.audio_origin_ || now > stamp + 100'000'000 || stamp > now + 100'000'000) {
		stamp = !media.audio_origin_ && now > 2 * duration ? now - 2 * duration : now;
		media.audio_origin_ = stamp;
		media.audio_samples_ = 0;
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
