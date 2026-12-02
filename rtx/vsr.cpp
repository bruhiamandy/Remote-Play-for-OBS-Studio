// SPDX-License-Identifier: MIT
#include "vsr-api.h"

#include <d3d11_4.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <nvsdk_ngx_helpers_vsr.h>

#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>

namespace {
using Microsoft::WRL::ComPtr;

std::mutex ngx_mutex;

struct Effect {
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<ID3D11Texture2D> input, output, staging;
	NVSDK_NGX_Parameter *parameters{};
	NVSDK_NGX_Handle *feature{};
	bool initialized{};
	uint32_t width{}, height{}, output_width{}, output_height{};

	~Effect()
	{
		if (feature)
			NVSDK_NGX_D3D11_ReleaseFeature(feature);
		if (parameters)
			NVSDK_NGX_D3D11_DestroyParameters(parameters);
		if (initialized)
			NVSDK_NGX_D3D11_Shutdown1(device.Get());
	}

	bool create_textures(uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h)
	{
		if (input && output && staging && width == w && height == h && output_width == out_w && output_height == out_h)
			return true;

		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = w;
		desc.Height = h;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, input.ReleaseAndGetAddressOf())))
			return false;

		desc.Width = out_w;
		desc.Height = out_h;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, output.ReleaseAndGetAddressOf())))
			return false;

		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.BindFlags = 0;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, staging.ReleaseAndGetAddressOf())))
			return false;

		width = w;
		height = h;
		output_width = out_w;
		output_height = out_h;
		return true;
	}
};

bool open_nvidia_device(Effect &effect)
{
	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return false;
	for (UINT i = 0; ; ++i) {
		ComPtr<IDXGIAdapter1> adapter;
		if (FAILED(factory->EnumAdapters1(i, &adapter)))
			return false;
		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc)) || desc.VendorId != 0x10de ||
		    (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
			continue;

		if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
			nullptr, 0, D3D11_SDK_VERSION, &effect.device, nullptr, &effect.context))) {
			ComPtr<ID3D11Multithread> multithread;
			if (SUCCEEDED(effect.context.As(&multithread)))
				multithread->SetMultithreadProtected(TRUE);
			return true;
		}
	}
}

int create(const wchar_t *runtime_dir, const wchar_t *cache_dir, void **instance)
{
	*instance = nullptr;
	std::lock_guard lock(ngx_mutex);
	try {
		const std::filesystem::path runtime(runtime_dir);
		if (!runtime.is_absolute() || !std::filesystem::is_regular_file(runtime / L"nvngx_vsr.dll"))
			return REMOTEREC_VSR_NO_RUNTIME;
		std::filesystem::create_directories(cache_dir);

		auto effect = std::make_unique<Effect>();
		if (!open_nvidia_device(*effect))
			return REMOTEREC_VSR_NO_DEVICE;

		const wchar_t *paths[] = {runtime_dir};
		NVSDK_NGX_FeatureCommonInfo options{};
		options.PathListInfo.Path = paths;
		options.PathListInfo.Length = 1;
		if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D11_Init(0, cache_dir, effect->device.Get(), &options)))
			return REMOTEREC_VSR_INITIALIZATION;
		effect->initialized = true;
		if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D11_GetCapabilityParameters(&effect->parameters)))
			return REMOTEREC_VSR_UNAVAILABLE;

		int available = 0;
		int driver = 0;
		effect->parameters->Get(NVSDK_NGX_Parameter_VSR_NeedsUpdatedDriver, &driver);
		effect->parameters->Get(NVSDK_NGX_Parameter_VSR_Available, &available);
		if (driver)
			return REMOTEREC_VSR_DRIVER;
		if (!available)
			return REMOTEREC_VSR_UNAVAILABLE;

		NVSDK_NGX_Feature_Create_Params parameters{};
		if (NVSDK_NGX_FAILED(NGX_D3D11_CREATE_VSR_EXT(effect->context.Get(), &effect->feature,
			effect->parameters, &parameters)))
			return REMOTEREC_VSR_INITIALIZATION;

		*instance = effect.release();
		return REMOTEREC_VSR_OK;
	} catch (...) {
		return REMOTEREC_VSR_INITIALIZATION;
	}
}

void destroy(void *instance)
{
	std::lock_guard lock(ngx_mutex);
	delete static_cast<Effect *>(instance);
}

int process(void *instance, const uint8_t *input, uint32_t width, uint32_t height, uint32_t stride,
	    uint8_t *output, uint32_t output_width, uint32_t output_height, uint32_t quality)
{
	if (!instance || !input || !output || !width || !height || width > 3840 || height > 2160 ||
	    output_width < width || output_height < height || output_width > 3840 || output_height > 2160 ||
	    stride < width * 4 || quality < 1 || quality > 4)
		return REMOTEREC_VSR_EVALUATION;
	std::lock_guard lock(ngx_mutex);
	auto &effect = *static_cast<Effect *>(instance);
	const auto failure = [&] {
		return FAILED(effect.device->GetDeviceRemovedReason()) ? REMOTEREC_VSR_DEVICE_LOST : REMOTEREC_VSR_EVALUATION;
	};

	if (!effect.create_textures(width, height, output_width, output_height))
		return failure();

	effect.context->UpdateSubresource(effect.input.Get(), 0, nullptr, input, stride, 0);
	NVSDK_NGX_D3D11_VSR_Eval_Params params{};
	params.pInput = effect.input.Get();
	params.pOutput = effect.output.Get();
	params.InputSubrectSize.Width = width;
	params.InputSubrectSize.Height = height;
	params.OutputSubrectSize.Width = output_width;
	params.OutputSubrectSize.Height = output_height;
	params.QualityLevel = static_cast<NVSDK_NGX_VSR_QualityLevel>(quality);
	if (NVSDK_NGX_FAILED(NGX_D3D11_EVALUATE_VSR_EXT(effect.context.Get(), effect.feature, effect.parameters, &params)))
		return failure();

	effect.context->CopyResource(effect.staging.Get(), effect.output.Get());
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(effect.context->Map(effect.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped)))
		return failure();

	const size_t pitch = static_cast<size_t>(output_width) * 4;
	const auto *pixels = static_cast<const uint8_t *>(mapped.pData);
	for (uint32_t row = 0; row < output_height; ++row)
		std::memcpy(output + row * pitch, pixels + row * mapped.RowPitch, pitch);
	effect.context->Unmap(effect.staging.Get(), 0);
	return REMOTEREC_VSR_OK;
}

const remoterec_vsr_api api{create, destroy, process};
}

extern "C" __declspec(dllexport) const remoterec_vsr_api *remoterec_get_vsr_api(uint32_t version)
{
	return version == 1 ? &api : nullptr;
}
