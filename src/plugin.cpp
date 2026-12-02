// SPDX-License-Identifier: AGPL-3.0-only
#include "session.hpp"
#include "psn.hpp"
#include "prompt.h"

#include <obs-module.h>
#include <windows.h>
#include <shellapi.h>

#include <charconv>
#include <cstring>
#include <string_view>
#include <memory>

OBS_DECLARE_MODULE()

namespace {
struct Source {
	explicit Source(obs_source_t *handle) : obs(handle), session(handle) {}
	obs_source_t *obs;
	Session session;
	std::string prompt_error;
};

const char *name(void *)
{
	return "PlayStation Remote Play";
}

void update(void *user, obs_data_t *settings)
{
	auto &source = *static_cast<Source *>(user);
	source.session.set_vsr(static_cast<unsigned>(obs_data_get_int(settings, "vsr_mode")),
			       static_cast<unsigned>(obs_data_get_int(settings, "vsr_quality")));
}

void *create(obs_data_t *settings, obs_source_t *source)
{
	try {
		auto instance = std::make_unique<Source>(source);
		obs_source_set_async_unbuffered(source, true);
		update(instance.get(), settings);
		return instance.release();
	} catch (...) {
		blog(LOG_ERROR, "[obs-ps5-remoteplay] Could not create source");
		return nullptr;
	}
}

void destroy(void *user)
{
	delete static_cast<Source *>(user);
}

void defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "profile", "ps5");
	obs_data_set_default_int(settings, "resolution", CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
	obs_data_set_default_int(settings, "fps", 60);
	obs_data_set_default_bool(settings, "hevc", true);
	obs_data_set_default_bool(settings, "hardware", true);
	obs_data_set_default_int(settings, "vsr_quality", 2);
}

StreamSettings stream_settings(Source &source)
{
	auto *settings = obs_source_get_settings(source.obs);
	StreamSettings result;
	result.address = obs_data_get_string(settings, "address");
	if (result.address.empty())
		result.address = obs_data_get_string(settings, "discovered_address");
	if (result.address.empty()) {
		auto hosts = source.session.discovered();
		if (hosts.size() == 1)
			result.address = hosts.front().second;
	}
	result.profile = obs_data_get_string(settings, "profile");
	result.resolution = static_cast<int>(obs_data_get_int(settings, "resolution"));
	if (result.resolution < CHIAKI_VIDEO_RESOLUTION_PRESET_360p || result.resolution > CHIAKI_VIDEO_RESOLUTION_PRESET_1080p)
		result.resolution = CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
	result.fps = obs_data_get_int(settings, "fps") == 30 ? 30 : 60;
	const auto bitrate = obs_data_get_int(settings, "bitrate");
	result.bitrate = bitrate >= 0 && bitrate <= 100000 ? static_cast<int>(bitrate) : 0;
	result.hevc = obs_data_get_bool(settings, "hevc");
	result.hardware = obs_data_get_bool(settings, "hardware");
	obs_data_release(settings);
	return result;
}

struct Prompt {
	const wchar_t *message;
	int limit;
	std::string answer;
};

INT_PTR CALLBACK prompt_input(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam)
{
	if (message == WM_INITDIALOG) {
		auto *prompt = reinterpret_cast<Prompt *>(lparam);
		SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(prompt));
		SetDlgItemTextW(dialog, IDC_PROMPT, prompt->message);
		SendDlgItemMessageW(dialog, IDC_INPUT, EM_SETLIMITTEXT, prompt->limit, 0);
		SetFocus(GetDlgItem(dialog, IDC_INPUT));
		return FALSE;
	}
	if (message != WM_COMMAND)
		return FALSE;
	if (LOWORD(wparam) == IDOK) {
		auto &prompt = *reinterpret_cast<Prompt *>(GetWindowLongPtrW(dialog, DWLP_USER));
		char buffer[4097]{};
		const int length = GetDlgItemTextA(dialog, IDC_INPUT, buffer, sizeof(buffer));
		prompt.answer.assign(buffer, length);
		SecureZeroMemory(buffer, sizeof(buffer));
		SetDlgItemTextW(dialog, IDC_INPUT, L"");
		EndDialog(dialog, IDOK);
		return TRUE;
	}
	if (LOWORD(wparam) == IDCANCEL) {
		EndDialog(dialog, IDCANCEL);
		return TRUE;
	}
	return FALSE;
}

std::string ask(const wchar_t *message, int limit)
{
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<const wchar_t *>(&prompt_input), &module))
		return {};
	Prompt prompt{message, limit, {}};
	DialogBoxParamW(module, MAKEINTRESOURCEW(IDD_INPUT), GetActiveWindow(), prompt_input,
			reinterpret_cast<LPARAM>(&prompt));
	return std::move(prompt.answer);
}

void pair(Source &source, StreamSettings settings)
{
	psn::Account account;
	if (settings.address.empty()) {
		source.prompt_error = "Select a discovered PS5 or enter its IPv4 address.";
		return;
	}
	if (!psn::get_account(settings.profile, account)) {
		source.prompt_error = "Sign in to PlayStation and complete the sign-in before pairing.";
		return;
	}
	auto pin = ask(L"On your PS5, open Settings → System → Remote Play → Link Device. Enter the eight-digit PIN.", 8);
	if (!pin.empty()) {
		const char *end = pin.data() + pin.size();
		uint32_t value{};
		const auto parsed = std::from_chars(pin.data(), end, value);
		if (pin.size() == 8 && parsed.ec == std::errc{} && parsed.ptr == end)
			source.session.command(Action::pair, std::move(settings), value);
		else
			source.prompt_error = "Enter all eight digits shown in Link Device.";
	}
	psn::erase(pin);
}

void list_consoles(obs_property_t *list, Session &session)
{
	obs_property_list_clear(list);
	obs_property_list_add_string(list, "Select a console", "");
	for (const auto &[name, address] : session.discovered())
		obs_property_list_add_string(list, name.c_str(), address.c_str());
}

bool click(obs_properties_t *properties, obs_property_t *property, void *user)
{
	if (!user)
		return false;
	auto &source = *static_cast<Source *>(user);
	const std::string_view button = obs_property_name(property);
	if (button != "refresh") {
		source.prompt_error.clear();
		if (button == "pair") {
			pair(source, stream_settings(source));
		} else if (button == "sign_in") {
			const auto url = psn::login_url();
			if (url.empty() || reinterpret_cast<INT_PTR>(ShellExecuteA(GetActiveWindow(), "open", url.c_str(), nullptr,
										  nullptr, SW_SHOWNORMAL)) <= 32)
				source.prompt_error = "Could not open PlayStation sign-in.";
			else
				source.prompt_error = "Sign in in your browser. Copy the full redirect page address, then select Complete sign-in.";
		} else if (button == "save_sign_in") {
			auto url = ask(L"Paste the full address shown in your browser after PlayStation sign-in. "
				       L"The redirect page can appear blank or show an error.", 4096);
			if (!url.empty())
				source.session.command(Action::sign_in, stream_settings(source), 0, std::move(url));
		} else {
			const auto action = button == "connect" ? Action::connect : button == "discover" ? Action::scan :
				button == "wake" ? Action::wake : Action::disconnect;
			source.session.command(action, stream_settings(source));
		}
	}
	list_consoles(obs_properties_get(properties, "discovered_address"), source.session);
	const auto status = source.prompt_error.empty() ? source.session.status() : source.prompt_error;
	obs_property_set_description(obs_properties_get(properties, "status"), status.c_str());
	return true;
}

obs_properties_t *properties(void *user)
{
	auto *list = obs_properties_create();
	obs_properties_add_text(list, "profile", "Credential profile", OBS_TEXT_DEFAULT);
	obs_properties_add_button2(list, "sign_in", "Sign in to PlayStation", click, user);
	obs_properties_add_button2(list, "save_sign_in", "Complete sign-in", click, user);
	auto *consoles = obs_properties_add_list(list, "discovered_address", "Console", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	if (user)
		list_consoles(consoles, static_cast<Source *>(user)->session);
	obs_properties_add_text(list, "address", "Manual IPv4 address (overrides Console)", OBS_TEXT_DEFAULT);
	obs_properties_add_button2(list, "discover", "Discover LAN consoles", click, user);
	obs_properties_add_button2(list, "pair", "Pair with console", click, user);
	obs_properties_add_button2(list, "wake", "Wake console", click, user);
	obs_properties_add_button2(list, "connect", "Connect", click, user);
	obs_properties_add_button2(list, "disconnect", "Disconnect", click, user);
	auto *resolution = obs_properties_add_list(list, "resolution", "Requested resolution", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(resolution, "1080p", CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
	obs_property_list_add_int(resolution, "720p", CHIAKI_VIDEO_RESOLUTION_PRESET_720p);
	obs_property_list_add_int(resolution, "540p", CHIAKI_VIDEO_RESOLUTION_PRESET_540p);
	obs_property_list_add_int(resolution, "360p", CHIAKI_VIDEO_RESOLUTION_PRESET_360p);
	auto *fps = obs_properties_add_list(list, "fps", "Requested frame rate", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fps, "60 fps", 60);
	obs_property_list_add_int(fps, "30 fps", 30);
	obs_properties_add_int(list, "bitrate", "Requested bitrate (kbps, 0 = preset)", 0, 100000, 1);
	obs_properties_add_bool(list, "hevc", "Prefer HEVC");
	obs_properties_add_bool(list, "hardware", "Prefer D3D11 hardware decoding");
	auto *enhancement = obs_properties_add_list(list, "vsr_mode", "RTX enhancement", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(enhancement, "Off", 0);
	obs_property_list_add_int(enhancement, "Clean 1080p (1:1)", 1080);
	obs_property_list_add_int(enhancement, "Enhance to 1440p", 1440);
	obs_property_list_add_int(enhancement, "Enhance to 4K", 2160);
	obs_properties_add_int(list, "vsr_quality", "RTX VSR quality", 1, 4, 1);
	const auto initial = user ? static_cast<Source *>(user)->session.status() : std::string("Disconnected");
	obs_properties_add_text(list, "status", initial.c_str(), OBS_TEXT_INFO);
	obs_properties_add_button2(list, "refresh", "Refresh status", click, user);
	return list;
}

obs_source_info source_info{};
}

bool obs_module_load()
{
	if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS)
		return false;
	source_info.id = "ps5_remote_play";
	source_info.type = OBS_SOURCE_TYPE_INPUT;
	source_info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	source_info.get_name = name;
	source_info.create = create;
	source_info.destroy = destroy;
	source_info.update = update;
	source_info.get_defaults = defaults;
	source_info.get_properties = properties;
	obs_register_source(&source_info);
	blog(LOG_INFO, "[obs-ps5-remoteplay] Registered PlayStation Remote Play");
	return true;
}
