// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include "../framegen/framegen-api.h"
#include <obs.h>
#include <windows.h>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

bool frame_generation_available();

class FrameGeneration {
public:
	~FrameGeneration();
	bool submit(obs_source_t *source, const obs_source_frame &output, const AVFrame &decoded,
		    uint64_t discontinuities) noexcept;
	void flush(obs_source_t *source);

	uint64_t generated() const { return generated_; }

private:
	bool open(unsigned width, unsigned height);
	bool copy_rgba(const obs_source_frame &output, const AVFrame &decoded);
	void send(obs_source_t *source, uint8_t *pixels, uint64_t timestamp) const;

	HMODULE module_{};
	HMODULE feature_{};
	const RemoterecFrameGenApi *api_{};
	void *instance_{};
	SwsContext *conversion_{};
	std::vector<uint8_t> previous_, current_, middle_;
	unsigned width_{}, height_{};
	uint64_t timestamp_{}, discontinuities_{}, generated_{};
	bool pending_{};
};
