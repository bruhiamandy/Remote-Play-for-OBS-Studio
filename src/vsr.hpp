// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <windows.h>
#include "../rtx/vsr-api.h"

extern "C" {
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

#include <vector>

enum class VsrState {
	off, waiting, active, adapter_missing, runtime_missing, no_device, driver,
	unavailable, initialization_failed, evaluation_failed, device_lost, input_unsupported,
};

const char *vsr_status(VsrState state);
bool vsr_components_present();

class Vsr {
public:
	~Vsr();
	VsrState process(const AVFrame &frame, unsigned width, unsigned height, unsigned quality);
	const uint8_t *pixels() const { return output_.data(); }
	void reset();

private:
	VsrState start();

	HMODULE module_{};
	const remoterec_vsr_api *api_{};
	void *instance_{};
	SwsContext *conversion_{};
	std::vector<uint8_t> input_, output_;
};
