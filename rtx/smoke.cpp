// SPDX-License-Identifier: MIT
#include "vsr-api.h"

#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <vector>

int wmain(int argc, wchar_t **argv)
{
	if (argc != 4)
		return 1;
	auto module = LoadLibraryExW(argv[1], nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!module)
		return 2;
	auto get_api = reinterpret_cast<remoterec_get_vsr_api_fn>(GetProcAddress(module, "remoterec_get_vsr_api"));
	auto api = get_api ? get_api(1) : nullptr;
	if (!api)
		return 3;

	void *effect = nullptr;
	const auto init = api->create(argv[2], argv[3], &effect);
	std::printf("RTX initialization result %d\n", init);
	if (init != REMOTEREC_VSR_OK)
		return 4;

	constexpr uint32_t width = 1920, height = 1080;
	std::vector<uint8_t> input(width * height * 4);
	for (uint32_t y = 0; y < height; ++y) {
		for (uint32_t x = 0; x < width; ++x) {
			auto *pixel = &input[(y * width + x) * 4];
			pixel[0] = static_cast<uint8_t>(32 + (x / 8 + y / 16) % 12 * 16);
			pixel[1] = static_cast<uint8_t>(16 + (x / 16 + y / 4) % 10 * 20);
			pixel[2] = 100;
			pixel[3] = 255;
		}
	}

	bool passed = true;
	for (const uint32_t out_w : {1920u, 2560u, 3840u}) {
		const uint32_t out_h = out_w * 9 / 16;
		std::vector<uint8_t> output(out_w * out_h * 4);
		std::vector<double> elapsed;
		int result = REMOTEREC_VSR_OK;
		for (int i = 0; i < 36 && result == REMOTEREC_VSR_OK; ++i) {
			const auto start = std::chrono::steady_clock::now();
			result = api->process(effect, input.data(), width, height, width * 4,
					      output.data(), out_w, out_h, 2);
			if (i >= 6)
				elapsed.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
		}
		size_t changed = 0;
		size_t alpha_errors = 0;
		for (size_t i = 3; i < output.size(); i += 4)
			alpha_errors += output[i] != 255;
		if (out_w == width) {
			for (size_t i = 0; i < input.size(); i += 4)
				changed += output[i] != input[i] || output[i + 1] != input[i + 1] || output[i + 2] != input[i + 2];
		}
		std::sort(elapsed.begin(), elapsed.end());
		std::printf("%ux%u quality 2 result %d, RGB pixels changed at 1:1 %zu", out_w, out_h, result, changed);
		if (!elapsed.empty())
			std::printf(", p50 %.2f ms p95 %.2f ms", elapsed[elapsed.size() / 2], elapsed[elapsed.size() * 95 / 100]);
		std::printf(", nonopaque output %zu\n", alpha_errors);
		passed = passed && result == REMOTEREC_VSR_OK && (out_w != width || changed > 0) &&
		         std::any_of(output.begin(), output.end(), [](uint8_t value) { return value > 0; });
	}
	api->destroy(effect);
	FreeLibrary(module);
	return passed ? 0 : 5;
}
