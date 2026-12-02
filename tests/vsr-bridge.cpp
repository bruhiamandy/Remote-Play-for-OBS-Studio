// SPDX-License-Identifier: AGPL-3.0-only
#include "../src/vsr.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
	const bool active = argc == 2 && std::strcmp(argv[1], "active") == 0;
	AVFrame *input = av_frame_alloc();
	if (!input)
		return 1;
	input->width = 1920;
	input->height = 1080;
	input->format = AV_PIX_FMT_YUV420P;
	input->color_range = AVCOL_RANGE_MPEG;
	input->colorspace = AVCOL_SPC_BT709;
	if (av_frame_get_buffer(input, 32) < 0) {
		av_frame_free(&input);
		return 2;
	}
	for (int y = 0; y < 1080; ++y) {
		for (int x = 0; x < 1920; ++x)
			input->data[0][y * input->linesize[0] + x] = static_cast<uint8_t>(32 + (x / 8 + y / 16) % 12 * 16);
	}
	for (int y = 0; y < 540; ++y) {
		std::memset(input->data[1] + y * input->linesize[1], 128, 960);
		std::memset(input->data[2] + y * input->linesize[2], 128, 960);
	}

	Vsr bridge;
	const auto state = bridge.process(*input, 1920, 1080, 2);
	std::puts(vsr_status(state));
	av_frame_free(&input);
	if (!active)
		return state == VsrState::adapter_missing ? 0 : 3;
	if (state != VsrState::active)
		return 4;
	return std::any_of(bridge.pixels(), bridge.pixels() + 1920 * 1080 * 4,
			   [](uint8_t pixel) { return pixel > 150 && pixel < 250; }) ? 0 : 5;
}
