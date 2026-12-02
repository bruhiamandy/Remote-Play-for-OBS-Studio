// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <windows.h>
#include <filesystem>
#include <string>

namespace obs_paths {
inline std::wstring environment(const wchar_t *name)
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

inline std::filesystem::path install_root()
{
	std::wstring executable(32768, L'\0');
	const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
	if (!length || length >= executable.size())
		return {};
	executable.resize(length);

	const auto architecture = std::filesystem::path(executable).parent_path();
	const auto bin = architecture.parent_path();
	if (_wcsicmp(architecture.filename().c_str(), L"64bit") != 0 || _wcsicmp(bin.filename().c_str(), L"bin") != 0)
		return {};
	return bin.parent_path();
}

inline std::filesystem::path shared_root()
{
	const std::filesystem::path program_data(environment(L"ProgramData"));
	return program_data.is_absolute() ? program_data / L"obs-studio" : std::filesystem::path{};
}

inline bool has_file(const std::filesystem::path &file)
{
	std::error_code error;
	return file.is_absolute() && std::filesystem::is_regular_file(file, error);
}
}
