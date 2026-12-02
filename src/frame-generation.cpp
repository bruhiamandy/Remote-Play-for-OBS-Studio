// SPDX-License-Identifier: AGPL-3.0-only
#include "frame-generation.hpp"
#include "obs-paths.hpp"

#include <array>
#include <cstring>

namespace {
const std::filesystem::path feature_dll(L"features/nvvfxvideoframegeneration/bin/nvVFXVideoFrameGeneration.dll");

struct Backend {
	std::filesystem::path adapter;
	std::filesystem::path feature;
};

Backend find_backend()
{
	const std::filesystem::path custom(obs_paths::environment(L"REMOTEREC_VFX_SDK"));
	static const auto install = obs_paths::install_root();
	const std::array roots{install / L"framegen", obs_paths::shared_root() / L"framegen"};
	const auto vfx_roots = custom.empty() ? roots : std::array{custom, std::filesystem::path{}};
	for (const auto &root : vfx_roots) {
		if (!root.is_absolute())
			continue;
		const auto bin = root / L"bin";
		const auto adapter = bin / L"remoterec-framegen.dll";
		if (obs_paths::has_file(adapter) && obs_paths::has_file(bin / L"NVVideoEffects.dll") &&
		    obs_paths::has_file(bin / L"NVCVImage.dll") && obs_paths::has_file(root / feature_dll))
			return {adapter, root / feature_dll};
	}
	for (const auto &root : roots) {
		const auto adapter = root / L"remoterec-rife.dll";
		const auto model = root / L"rife-v4";
		if (obs_paths::has_file(adapter) && obs_paths::has_file(model / L"flownet.param") &&
		    obs_paths::has_file(model / L"flownet.bin"))
			return {adapter, {}};
	}
	return {};
}
}

bool frame_generation_available()
{
	return !find_backend().adapter.empty();
}

FrameGeneration::~FrameGeneration()
{
	if (instance_)
		api_->destroy(instance_);
	if (feature_)
		FreeLibrary(feature_);
	if (module_)
		FreeLibrary(module_);
	sws_freeContext(conversion_);
}

bool FrameGeneration::open(unsigned width, unsigned height)
{
	if (!module_) {
		const auto backend = find_backend();
		if (backend.adapter.empty())
			return false;
		module_ = LoadLibraryExW(backend.adapter.c_str(), nullptr,
					 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
		if (!module_)
			return false;
		if (!backend.feature.empty()) {
			feature_ = LoadLibraryExW(backend.feature.c_str(), nullptr,
						  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
			if (!feature_)
				return false;
		}
		const auto symbol = GetProcAddress(module_, "remoterec_get_framegen_api");
		RemoterecGetFrameGenApi get_api{};
		static_assert(sizeof(symbol) == sizeof(get_api));
		std::memcpy(&get_api, &symbol, sizeof(get_api));
		api_ = get_api ? get_api(1) : nullptr;
		if (!api_)
			return false;
	}
	if (instance_)
		api_->destroy(instance_);
	instance_ = api_->create(width, height);
	if (!instance_)
		return false;
	width_ = width;
	height_ = height;
	const size_t bytes = static_cast<size_t>(width) * height * 4;
	previous_.resize(bytes);
	current_.resize(bytes);
	middle_.resize(bytes);
	return true;
}

bool FrameGeneration::copy_rgba(const obs_source_frame &output, const AVFrame &decoded)
{
	const auto stride = width_ * 4;
	if (output.format == VIDEO_FORMAT_RGBA) {
		for (unsigned y = 0; y < height_; ++y)
			std::memcpy(current_.data() + y * stride, output.data[0] + y * output.linesize[0], stride);
		return true;
	}
	conversion_ = sws_getCachedContext(conversion_, decoded.width, decoded.height,
		static_cast<AVPixelFormat>(decoded.format), decoded.width, decoded.height,
		AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
	if (!conversion_)
		return false;
	const bool sd = decoded.colorspace == AVCOL_SPC_SMPTE170M || decoded.colorspace == AVCOL_SPC_BT470BG;
	const auto *matrix = sws_getCoefficients(sd ? SWS_CS_ITU601 : SWS_CS_ITU709);
	if (sws_setColorspaceDetails(conversion_, matrix, output.full_range, matrix, 1, 0, 1 << 16, 1 << 16) < 0)
		return false;
	uint8_t *planes[] = {current_.data(), nullptr, nullptr, nullptr};
	int strides[] = {static_cast<int>(stride), 0, 0, 0};
	return sws_scale(conversion_, decoded.data, decoded.linesize, 0, decoded.height, planes, strides) == decoded.height;
}

void FrameGeneration::send(obs_source_t *source, uint8_t *pixels, uint64_t timestamp) const
{
	obs_source_frame frame{};
	frame.format = VIDEO_FORMAT_RGBA;
	frame.full_range = true;
	frame.data[0] = pixels;
	frame.linesize[0] = width_ * 4;
	frame.width = width_;
	frame.height = height_;
	frame.timestamp = timestamp;
	obs_source_output_video(source, &frame);
}

void FrameGeneration::flush(obs_source_t *source)
{
	if (pending_)
		send(source, previous_.data(), timestamp_);
	pending_ = false;
}

bool FrameGeneration::submit(obs_source_t *source, const obs_source_frame &output, const AVFrame &decoded,
			     uint64_t discontinuities) noexcept
{
	try {
		if (output.width != width_ || output.height != height_) {
			flush(source);
			if (!open(output.width, output.height))
				return false;
		}
		if (!copy_rgba(output, decoded))
			return false;

		if (pending_) {
			const auto duration = output.timestamp > timestamp_ ? output.timestamp - timestamp_ : 0;
			// A loss, dropped frame, or long pause breaks the interpolation pair.
			const bool adjacent = duration >= 8'000'000 && duration <= 60'000'000 &&
					      discontinuities == discontinuities_;
			if (adjacent && !api_->generate(instance_, previous_.data(), current_.data(), middle_.data()))
				return false;
			send(source, previous_.data(), timestamp_);
			if (adjacent) {
				send(source, middle_.data(), timestamp_ + duration / 2);
				++generated_;
			}
		}
		previous_.swap(current_);
		timestamp_ = output.timestamp;
		discontinuities_ = discontinuities;
		pending_ = true;
		return true;
	} catch (...) {
		return false;
	}
}
