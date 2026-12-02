// SPDX-License-Identifier: MIT
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum remoterec_vsr_result {
	REMOTEREC_VSR_OK,
	REMOTEREC_VSR_NO_RUNTIME,
	REMOTEREC_VSR_NO_DEVICE,
	REMOTEREC_VSR_DRIVER,
	REMOTEREC_VSR_UNAVAILABLE,
	REMOTEREC_VSR_INITIALIZATION,
	REMOTEREC_VSR_EVALUATION,
	REMOTEREC_VSR_DEVICE_LOST,
};

typedef struct remoterec_vsr_api {
	int (*create)(const wchar_t *runtime_dir, const wchar_t *cache_dir, void **instance);
	void (*destroy)(void *instance);
	int (*process)(void *instance, const uint8_t *input, uint32_t width, uint32_t height, uint32_t stride,
		       uint8_t *output, uint32_t output_width, uint32_t output_height, uint32_t quality);
} remoterec_vsr_api;

typedef const remoterec_vsr_api *(*remoterec_get_vsr_api_fn)(uint32_t version);

#ifdef __cplusplus
}
#endif
