// SPDX-License-Identifier: AGPL-3.0-only
#include "../framegen-api.h"
#include "rife.h"

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

namespace {
std::mutex gpu_mutex;
unsigned gpu_users{};

struct Gpu {
	int index = -1;

	Gpu()
	{
		std::lock_guard lock(gpu_mutex);
		if (!gpu_users && ncnn::create_gpu_instance() != 0)
			return;
		if (ncnn::get_gpu_count() > 0)
			index = ncnn::get_default_gpu_index();
		if (index >= 0)
			++gpu_users;
		else if (!gpu_users)
			ncnn::destroy_gpu_instance();
	}

	~Gpu()
	{
		std::lock_guard lock(gpu_mutex);
		if (index >= 0 && --gpu_users == 0)
			ncnn::destroy_gpu_instance();
	}
};

struct Effect {
	Gpu gpu;
	std::unique_ptr<RIFE> model;
	int width{}, height{}, model_width{}, model_height{};
	ncnn::Mat previous, current, middle;
	std::vector<uint8_t> rgb;
};

void *create(unsigned width, unsigned height) noexcept
{
	try {
		static const int module_marker{};
		HMODULE module{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(&module_marker), &module))
			return nullptr;
		std::wstring path(32768, L'\0');
		const auto length = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
		if (!length || length >= path.size())
			return nullptr;
		path.resize(length);
		const auto models = std::filesystem::path(path).parent_path() / L"rife-v4";

		auto effect = std::make_unique<Effect>();
		if (effect->gpu.index < 0 || !width || !height)
			return nullptr;
		effect->model = std::make_unique<RIFE>(effect->gpu.index, false, false, false, 1, false, true);
		if (effect->model->load(models.wstring()) != 0)
			return nullptr;
		effect->width = width;
		effect->height = height;
		const double scale = std::min({1.0, 1280.0 / width, 720.0 / height});
		effect->model_width = std::max(1, static_cast<int>(width * scale));
		effect->model_height = std::max(1, static_cast<int>(height * scale));
		for (auto *frame : {&effect->previous, &effect->current, &effect->middle}) {
			frame->create(effect->model_width, effect->model_height, size_t{3}, 3);
			if (frame->empty())
				return nullptr;
		}
		effect->rgb.resize(static_cast<size_t>(width) * height * 3);
		return effect.release();
	} catch (...) {
		return nullptr;
	}
}

void destroy(void *instance)
{
	delete static_cast<Effect *>(instance);
}

bool generate(void *instance, const uint8_t *previous, const uint8_t *current, uint8_t *middle) noexcept
{
	try {
		auto &effect = *static_cast<Effect *>(instance);
		const size_t pixels = static_cast<size_t>(effect.width) * effect.height;
		auto prepare = [&](const uint8_t *rgba, ncnn::Mat &input) {
			for (size_t i = 0; i < pixels; ++i) {
				effect.rgb[3 * i] = rgba[4 * i + 2];
				effect.rgb[3 * i + 1] = rgba[4 * i + 1];
				effect.rgb[3 * i + 2] = rgba[4 * i];
			}
			ncnn::resize_bilinear_c3(effect.rgb.data(), effect.width, effect.height,
						static_cast<uint8_t *>(input.data), effect.model_width, effect.model_height);
		};
		prepare(previous, effect.previous);
		prepare(current, effect.current);
		if (effect.model->process(effect.previous, effect.current, 0.5f, effect.middle) != 0 ||
		    effect.middle.empty())
			return false;
		ncnn::resize_bilinear_c3(static_cast<const uint8_t *>(effect.middle.data), effect.model_width,
					effect.model_height, effect.rgb.data(), effect.width, effect.height);
		for (size_t i = 0; i < pixels; ++i) {
			middle[4 * i] = effect.rgb[3 * i + 2];
			middle[4 * i + 1] = effect.rgb[3 * i + 1];
			middle[4 * i + 2] = effect.rgb[3 * i];
			middle[4 * i + 3] = 255;
		}
		return true;
	} catch (...) {
		return false;
	}
}

const RemoterecFrameGenApi api{create, destroy, generate};
}

extern "C" __declspec(dllexport) const RemoterecFrameGenApi *remoterec_get_framegen_api(unsigned version)
{
	return version == 1 ? &api : nullptr;
}
