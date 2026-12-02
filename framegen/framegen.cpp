// SPDX-License-Identifier: AGPL-3.0-only
#include "framegen-api.h"

#include <nvCVImage.h>
#include <nvVideoEffects.h>
#include <nvVFXVideoFrameGeneration.h>
#include <cstring>
#include <memory>
#include <new>

namespace {
struct Effect {
	NvVFX_Handle handle{};
	NvCVImage previous{}, current{}, middle{};

	~Effect()
	{
		if (handle)
			NvVFX_DestroyEffect(handle);
	}
};

void *create(unsigned width, unsigned height)
{
	std::unique_ptr<Effect> effect(new (std::nothrow) Effect{});
	if (!effect)
		return nullptr;
	for (auto *image : {&effect->previous, &effect->current, &effect->middle}) {
		if (NvCVImage_Alloc(image, width, height, NVCV_RGBA, NVCV_U8, NVCV_INTERLEAVED,
				    NVCV_CPU_PINNED, 32) != NVCV_SUCCESS)
			return nullptr;
	}
	if (NvVFX_CreateEffect(NVVFX_FX_VIDEO_FRAME_GENERATION, &effect->handle) != NVCV_SUCCESS ||
	    NvVFX_SetCudaStream(effect->handle, NVVFX_CUDA_STREAM, nullptr) != NVCV_SUCCESS ||
	    NvVFX_SetU32(effect->handle, NVVFX_INPUT_WIDTH, width) != NVCV_SUCCESS ||
	    NvVFX_SetU32(effect->handle, NVVFX_INPUT_HEIGHT, height) != NVCV_SUCCESS ||
	    NvVFX_SetU32(effect->handle, NVVFXVIDEOFRAMEGENERATION_MODE,
			 NVVFXVIDEOFRAMEGENERATION_MODE_MEDIUM) != NVCV_SUCCESS ||
	    NvVFX_Load(effect->handle) != NVCV_SUCCESS ||
	    NvVFX_SetImage(effect->handle, NVVFX_INPUT_IMAGE_0, &effect->previous) != NVCV_SUCCESS ||
	    NvVFX_SetImage(effect->handle, NVVFX_INPUT_IMAGE_1, &effect->current) != NVCV_SUCCESS ||
	    NvVFX_SetImage(effect->handle, NVVFX_OUTPUT_IMAGE, &effect->middle) != NVCV_SUCCESS ||
	    NvVFX_SetU32(effect->handle, NVVFXVIDEOFRAMEGENERATION_FRAME_MULTIPLIER, 2) != NVCV_SUCCESS)
		return nullptr;
	return effect.release();
}

void destroy(void *instance)
{
	delete static_cast<Effect *>(instance);
}

bool generate(void *instance, const uint8_t *previous, const uint8_t *current, uint8_t *middle)
{
	auto &effect = *static_cast<Effect *>(instance);
	const size_t stride = static_cast<size_t>(effect.middle.width) * 4;
	for (unsigned y = 0; y < effect.middle.height; ++y) {
		std::memcpy(static_cast<uint8_t *>(effect.previous.pixels) + y * effect.previous.pitch,
			    previous + y * stride, stride);
		std::memcpy(static_cast<uint8_t *>(effect.current.pixels) + y * effect.current.pitch,
			    current + y * stride, stride);
	}
	if (NvVFX_SetU32(effect.handle, NVVFXVIDEOFRAMEGENERATION_FRAME_INDEX, 1) != NVCV_SUCCESS ||
	    NvVFX_Run(effect.handle, 0) != NVCV_SUCCESS)
		return false;
	for (unsigned y = 0; y < effect.middle.height; ++y) {
		auto *row = middle + y * stride;
		std::memcpy(row, static_cast<const uint8_t *>(effect.middle.pixels) + y * effect.middle.pitch, stride);
		for (size_t alpha = 3; alpha < stride; alpha += 4)
			row[alpha] = 255;
	}
	return true;
}

const RemoterecFrameGenApi api{create, destroy, generate};
}

extern "C" __declspec(dllexport) const RemoterecFrameGenApi *remoterec_get_framegen_api(unsigned version)
{
	return version == 1 ? &api : nullptr;
}
