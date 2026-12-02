// SPDX-License-Identifier: AGPL-3.0-only
#include "vsr.hpp"

#include <cstring>
#include <filesystem>
#include <string>

namespace {
std::wstring environment(const wchar_t *name)
{
	const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
	if (!size)
		return {};
	std::wstring value(size, L'\0');
	const DWORD actual = GetEnvironmentVariableW(name, value.data(), size);
	if (!actual || actual >= size)
		return {};
	value.resize(actual);
	return value;
}

std::filesystem::path obs_install_root()
{
	std::wstring executable(32768, L'\0');
	const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
	if (!length || length >= executable.size())
		return {};
	executable.resize(length);

	const auto architecture = std::filesystem::path(executable).parent_path();
	const auto bin = architecture.parent_path();
	// OBS runs from <install>/bin/64bit for both standard and portable installs.
	if (_wcsicmp(architecture.filename().c_str(), L"64bit") != 0 || _wcsicmp(bin.filename().c_str(), L"bin") != 0)
		return {};
	return bin.parent_path();
}

bool has_file(const std::filesystem::path &file)
{
	std::error_code error;
	return file.is_absolute() && std::filesystem::is_regular_file(file, error);
}

struct Components {
	std::filesystem::path adapter;
	std::filesystem::path runtime;
};

Components find_components()
{
	Components paths{environment(L"REMOTEREC_VSR_ADAPTER"), environment(L"REMOTEREC_VSR_RUNTIME")};
	if (!paths.adapter.empty() && !paths.runtime.empty())
		return paths;

	static const auto install_root = obs_install_root();
	const std::filesystem::path program_data(environment(L"ProgramData"));
	const auto shared_root = program_data.is_absolute() ? program_data / L"obs-studio" : std::filesystem::path{};
	const auto roots = {install_root, shared_root};
	if (paths.runtime.empty()) {
		const std::filesystem::path sdk_release(L"bin/Windows/x64/rel");
		for (const auto &root : roots) {
			const auto local = root / L"rtx";
			for (const auto &candidate : {local, root / L"RTX_Video_SDK_v1.1.0" / sdk_release,
						     root / L"rtx-video" / sdk_release, local / sdk_release,
						     root / sdk_release}) {
				if (has_file(candidate / L"nvngx_vsr.dll")) {
					paths.runtime = candidate;
					break;
				}
			}
			if (!paths.runtime.empty())
				break;
		}
	}
	if (paths.adapter.empty()) {
		for (const auto &root : roots) {
			const auto candidate = root / L"rtx/remoterec-vsr.dll";
			if (has_file(candidate)) {
				paths.adapter = candidate;
				break;
			}
		}
		if (paths.adapter.empty() && paths.runtime.is_absolute())
			paths.adapter = paths.runtime / L"remoterec-vsr.dll";
	}
	return paths;
}

VsrState check_components(const Components &paths)
{
	if (!has_file(paths.adapter))
		return VsrState::adapter_missing;
	if (!has_file(paths.runtime / L"nvngx_vsr.dll"))
		return VsrState::runtime_missing;
	return VsrState::waiting;
}

VsrState translate(int result)
{
	switch (result) {
	case REMOTEREC_VSR_OK: return VsrState::active;
	case REMOTEREC_VSR_NO_RUNTIME: return VsrState::runtime_missing;
	case REMOTEREC_VSR_NO_DEVICE: return VsrState::no_device;
	case REMOTEREC_VSR_DRIVER: return VsrState::driver;
	case REMOTEREC_VSR_UNAVAILABLE: return VsrState::unavailable;
	case REMOTEREC_VSR_INITIALIZATION: return VsrState::initialization_failed;
	case REMOTEREC_VSR_DEVICE_LOST: return VsrState::device_lost;
	default: return VsrState::evaluation_failed;
	}
}
}

bool vsr_components_present()
{
	return check_components(find_components()) == VsrState::waiting;
}

const char *vsr_status(VsrState state)
{
	switch (state) {
	case VsrState::off: return "RTX VSR off";
	case VsrState::waiting: return "RTX VSR waiting for a frame";
	case VsrState::active: return "RTX VSR active";
	case VsrState::adapter_missing: return "RTX VSR bypassed (optional adapter unavailable)";
	case VsrState::runtime_missing: return "RTX VSR bypassed (NVIDIA runtime missing)";
	case VsrState::no_device: return "RTX VSR bypassed (compatible GPU unavailable)";
	case VsrState::driver: return "RTX VSR bypassed (driver update required)";
	case VsrState::unavailable: return "RTX VSR bypassed (model or feature unavailable)";
	case VsrState::initialization_failed: return "RTX VSR bypassed (initialization failed)";
	case VsrState::evaluation_failed: return "RTX VSR bypassed (frame evaluation failed)";
	case VsrState::device_lost: return "RTX VSR bypassed (GPU device lost)";
	case VsrState::input_unsupported: return "RTX VSR bypassed (unsupported input size or format)";
	}
	return "";
}

Vsr::~Vsr()
{
	reset();
	sws_freeContext(conversion_);
}

void Vsr::reset()
{
	if (instance_)
		api_->destroy(instance_);
	if (module_)
		FreeLibrary(module_);
	instance_ = nullptr;
	api_ = nullptr;
	module_ = nullptr;
}

VsrState Vsr::start()
{
	const auto paths = find_components();
	const auto availability = check_components(paths);
	if (availability != VsrState::waiting)
		return availability;

	module_ = LoadLibraryExW(paths.adapter.c_str(), nullptr,
				 LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!module_)
		return VsrState::adapter_missing;

	const auto symbol = GetProcAddress(module_, "remoterec_get_vsr_api");
	static_assert(sizeof(symbol) == sizeof(remoterec_get_vsr_api_fn));
	remoterec_get_vsr_api_fn get_api{};
	std::memcpy(&get_api, &symbol, sizeof(get_api));
	api_ = get_api ? get_api(1) : nullptr;
	if (!api_)
		return VsrState::adapter_missing;

	const auto cache = std::filesystem::temp_directory_path() / L"RemoteRec-NGX";
	return translate(api_->create(paths.runtime.c_str(), cache.c_str(), &instance_));
}

VsrState Vsr::process(const AVFrame &frame, unsigned width, unsigned height, unsigned quality)
{
	try {
		if (!instance_) {
			const auto available = start();
			if (available != VsrState::active) {
				reset();
				return available;
			}
		}

		conversion_ = sws_getCachedContext(conversion_, frame.width, frame.height,
			static_cast<AVPixelFormat>(frame.format), frame.width, frame.height,
			AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
		if (!conversion_)
			return VsrState::input_unsupported;

		const bool sd_matrix = frame.colorspace == AVCOL_SPC_SMPTE170M || frame.colorspace == AVCOL_SPC_BT470BG;
		const bool full = frame.color_range == AVCOL_RANGE_JPEG || frame.format == AV_PIX_FMT_YUVJ420P;
		const auto *coefficients = sws_getCoefficients(sd_matrix ? SWS_CS_ITU601 : SWS_CS_ITU709);
		if (sws_setColorspaceDetails(conversion_, coefficients, full, coefficients, 1, 0, 1 << 16, 1 << 16) < 0)
			return VsrState::input_unsupported;

		input_.resize(static_cast<size_t>(frame.width) * frame.height * 4);
		output_.resize(static_cast<size_t>(width) * height * 4);
		uint8_t *planes[] = {input_.data(), nullptr, nullptr, nullptr};
		int strides[] = {frame.width * 4, 0, 0, 0};
		if (sws_scale(conversion_, frame.data, frame.linesize, 0, frame.height, planes, strides) != frame.height)
			return VsrState::input_unsupported;

		const auto result = translate(api_->process(instance_, input_.data(), frame.width, frame.height, strides[0],
							    output_.data(), width, height, quality));
		if (result == VsrState::device_lost)
			reset();
		return result;
	} catch (...) {
		reset();
		return VsrState::evaluation_failed;
	}
}
