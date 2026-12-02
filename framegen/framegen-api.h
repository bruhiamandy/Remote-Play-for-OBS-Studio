// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <cstdint>

struct RemoterecFrameGenApi {
	void *(*create)(unsigned width, unsigned height);
	void (*destroy)(void *instance);
	bool (*generate)(void *instance, const uint8_t *previous, const uint8_t *current, uint8_t *middle);
};

using RemoterecGetFrameGenApi = const RemoterecFrameGenApi *(*)(unsigned version);
