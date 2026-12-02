// SPDX-License-Identifier: AGPL-3.0-only
#include "session.hpp"
#include "obs-profile.hpp"
#include "psn.hpp"
#include "prompt.h"

#include <obs-module.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <shellapi.h>
#include <curl/curl.h>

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
	std::string browser_profile;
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
	obs_source_set_async_decoupled(source.obs, obs_data_get_bool(settings, "low_latency_monitor"));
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
	obs_data_set_default_int(settings, "fps", 0);
	obs_data_set_default_bool(settings, "hevc", true);
	obs_data_set_default_bool(settings, "hardware", true);
	obs_data_set_default_int(settings, "vsr_quality", 2);
}

StreamSettings stream_settings(Source &source, obs_data_t *settings)
{
	StreamSettings result;
	result.address = obs_data_get_string(settings, "discovered_address");
	// OBS stores the displayed text for an editable combo, including a discovered console's name.
	if (const auto split = result.address.rfind(" ("); split != std::string::npos && result.address.ends_with(')'))
		result.address = result.address.substr(split + 2, result.address.size() - split - 3);
	if (result.address.empty())
		result.address = obs_data_get_string(settings, "address");
	if (result.address.empty()) {
		auto hosts = source.session.discovered();
		if (hosts.size() == 1)
			result.address = hosts.front().second;
	}
	result.profile = obs_data_get_string(settings, "profile");
	result.resolution = static_cast<int>(obs_data_get_int(settings, "resolution"));
	if (result.resolution < CHIAKI_VIDEO_RESOLUTION_PRESET_360p || result.resolution > CHIAKI_VIDEO_RESOLUTION_PRESET_1080p)
		result.resolution = CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
	const auto fps = obs_data_get_int(settings, "fps");
	result.fps = fps == 30 || fps == 60 ? static_cast<int>(fps) : 0;
	const auto bitrate = obs_data_get_int(settings, "bitrate");
	result.bitrate = bitrate > 0 && bitrate <= 10'000'000 ? static_cast<int>(bitrate) : 0;
	result.hevc = obs_data_get_bool(settings, "hevc");
	result.hardware = obs_data_get_bool(settings, "hardware");
	result.allow_psn = obs_data_get_bool(settings, "allow_psn");
	result.psn_console = obs_data_get_string(settings, "psn_console");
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
	for (const auto &[name, address] : session.discovered())
		obs_property_list_add_string(list, name.c_str(), address.c_str());
}

enum class Step { discover, sign_in, sign_in_complete, pair, connect, disconnect, cancel };

Step next_step(Source &source, const StreamSettings &settings)
{
	const auto phase = source.session.phase();
	if (phase == Phase::connecting)
		return Step::disconnect;
	if (phase == Phase::working)
		return Step::cancel;
	in_addr ipv4{};
	const bool lan = InetPtonA(AF_INET, settings.address.c_str(), &ipv4) == 1;
	if (!lan && !settings.allow_psn)
		return Step::discover;
	if (lan && Session::paired(settings.profile))
		return Step::connect;
	if (source.browser_profile == settings.profile)
		return Step::sign_in_complete;
	psn::Account account;
	if (!psn::get_account(settings.profile, account))
		return Step::sign_in;
	return lan ? Step::pair : Step::connect;
}

const char *step_name(Step step)
{
	switch (step) {
	case Step::discover: return "Discover consoles";
	case Step::sign_in: return "Sign in to PlayStation";
	case Step::sign_in_complete: return "Complete sign-in";
	case Step::pair: return "Pair console";
	case Step::connect: return "Connect";
	case Step::disconnect: return "Disconnect";
	case Step::cancel: return "Cancel";
	}
	return "";
}

void refresh(obs_properties_t *properties, Source &source, obs_data_t *settings)
{
	const auto stream = stream_settings(source, settings);
	const auto step = next_step(source, stream);
	obs_property_set_description(obs_properties_get(properties, "connection"), step_name(step));
	obs_property_set_visible(obs_properties_get(properties, "advanced_settings"), obs_data_get_bool(settings, "advanced"));
	obs_property_set_visible(obs_properties_get(properties, "vsr_quality"), obs_data_get_int(settings, "vsr_mode") != 0);

	const bool idle = source.session.phase() == Phase::idle;
	obs_property_set_enabled(obs_properties_get(properties, "discover_again"), idle);
	obs_property_set_enabled(obs_properties_get(properties, "pair_again"), idle && !stream.address.empty());
	obs_property_set_enabled(obs_properties_get(properties, "wake"), step == Step::connect);
	auto *record = obs_properties_get(properties, "record_original");
	const bool recording = source.session.recording();
	obs_property_set_description(record, recording ? "Stop original recording" : "Start original recording");
	obs_property_set_enabled(record, recording || source.session.phase() == Phase::connecting);
	const auto status = source.prompt_error.empty() ? source.session.status() : source.prompt_error;
	obs_property_set_description(obs_properties_get(properties, "status"), status.c_str());
}

bool changed(void *user, obs_properties_t *properties, obs_property_t *, obs_data_t *settings)
{
	if (!user)
		return false;
	auto &source = *static_cast<Source *>(user);
	source.prompt_error.clear();
	refresh(properties, source, settings);
	return true;
}

bool click(obs_properties_t *properties, obs_property_t *property, void *user)
{
	if (!user)
		return false;
	auto &source = *static_cast<Source *>(user);
	auto *settings = obs_source_get_settings(source.obs);
	auto stream = stream_settings(source, settings);
	const std::string_view button = obs_property_name(property);
	source.prompt_error.clear();
	if (button == "record_original") {
		std::string folder = obs_data_get_string(settings, "record_folder");
		if (!source.session.recording() && folder.empty())
			folder = obs_profile::recording_directory();
		source.session.toggle_recording(folder);
	} else if (button == "wake") {
		source.session.command(Action::wake, stream);
	} else if (button == "discover_again") {
		source.session.command(Action::scan);
	} else if (button == "pair_again") {
		pair(source, stream);
	} else if (button == "connection") {
		switch (next_step(source, stream)) {
		case Step::discover:
			source.session.command(Action::scan);
			break;
		case Step::sign_in: {
			const auto url = psn::login_url();
			if (url.empty() || reinterpret_cast<INT_PTR>(ShellExecuteA(GetActiveWindow(), "open", url.c_str(), nullptr,
										  nullptr, SW_SHOWNORMAL)) <= 32) {
				source.prompt_error = "Could not open PlayStation sign-in.";
			} else {
				source.browser_profile = stream.profile;
				source.prompt_error = "Sign in in your browser and copy the redirect page address.";
			}
			break;
		}
		case Step::sign_in_complete: {
			auto url = ask(L"Paste the full address shown in your browser after PlayStation sign-in. "
				       L"The redirect page can appear blank or show an error.", 4096);
			if (!url.empty()) {
				source.browser_profile.clear();
				source.session.command(Action::sign_in, stream, 0, std::move(url));
			}
			break;
		}
		case Step::pair:
			pair(source, stream);
			break;
		case Step::connect:
			if (!stream.fps)
				stream.fps = obs_profile::source_fps();
			if (!stream.bitrate)
				stream.bitrate = obs_profile::streaming_bitrate_kbps();
			source.session.command(Action::connect, stream);
			break;
		case Step::disconnect:
		case Step::cancel:
			source.session.command(Action::disconnect);
			break;
		}
	}
	refresh(properties, source, settings);
	obs_data_release(settings);
	return true;
}

obs_properties_t *properties(void *user)
{
	auto *list = obs_properties_create();
	auto *consoles = obs_properties_add_list(list, "discovered_address", "Console or IPv4 address",
						OBS_COMBO_TYPE_EDITABLE, OBS_COMBO_FORMAT_STRING);
	obs_property_set_modified_callback2(consoles, changed, user);
	if (user)
		list_consoles(consoles, static_cast<Source *>(user)->session);
	obs_properties_add_button2(list, "connection", "Discover consoles", click, user);

	auto *enhancement = obs_properties_add_list(list, "vsr_mode", "RTX enhancement", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(enhancement, "Off", 0);
	obs_property_list_add_int(enhancement, "Clean 1080p", 1080);
	obs_property_list_add_int(enhancement, "1440p", 1440);
	obs_property_list_add_int(enhancement, "4K", 2160);
	obs_property_set_modified_callback2(enhancement, changed, user);
	obs_properties_add_int(list, "vsr_quality", "RTX VSR quality", 1, 4, 1);
	obs_properties_add_text(list, "status", "Disconnected", OBS_TEXT_INFO);
	obs_property_set_modified_callback2(obs_properties_add_bool(list, "advanced", "Show advanced settings"), changed, user);

	auto *advanced = obs_properties_create();
	obs_property_set_modified_callback2(obs_properties_add_text(advanced, "profile", "Credential profile", OBS_TEXT_DEFAULT), changed, user);
	obs_properties_add_text(advanced, "controller_help", "For a controller connected to the console, use a separate capture account.", OBS_TEXT_INFO);
	obs_properties_add_button2(advanced, "discover_again", "Refresh LAN discovery", click, user);
	obs_properties_add_button2(advanced, "pair_again", "Pair console again", click, user);
	obs_properties_add_button2(advanced, "wake", "Wake console", click, user);
	auto *resolution = obs_properties_add_list(advanced, "resolution", "Requested resolution", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(resolution, "1080p", CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
	obs_property_list_add_int(resolution, "720p", CHIAKI_VIDEO_RESOLUTION_PRESET_720p);
	obs_property_list_add_int(resolution, "540p", CHIAKI_VIDEO_RESOLUTION_PRESET_540p);
	obs_property_list_add_int(resolution, "360p", CHIAKI_VIDEO_RESOLUTION_PRESET_360p);
	auto *fps = obs_properties_add_list(advanced, "fps", "Requested frame rate", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fps, "Use OBS frame rate", 0);
	obs_property_list_add_int(fps, "60 fps", 60);
	obs_property_list_add_int(fps, "30 fps", 30);
	obs_properties_add_int(advanced, "bitrate", "Video bitrate override (kbps, 0 = OBS)", 0, 10'000'000, 1);
	obs_properties_add_bool(advanced, "hevc", "Prefer HEVC");
	obs_properties_add_bool(advanced, "hardware", "Prefer D3D11 hardware decoding");
	auto *monitor = obs_properties_add_bool(advanced, "low_latency_monitor", "Low-latency audio monitoring");
	obs_property_set_long_description(monitor,
		"Play monitored audio without OBS's video timing buffer. Use this if live monitoring trails the picture.");
	obs_property_set_modified_callback2(obs_properties_add_bool(advanced, "allow_psn", "Allow PSN connection away from LAN"),
					   changed, user);
	obs_properties_add_text(advanced, "psn_console", "PSN console name (if multiple PS5s)", OBS_TEXT_DEFAULT);
	auto *folder = obs_properties_add_path(advanced, "record_folder", "Original MKV folder override",
					     OBS_PATH_DIRECTORY, nullptr, nullptr);
	obs_property_set_long_description(folder, "Leave blank to use the current OBS recording folder.");
	obs_properties_add_button2(advanced, "record_original", "Start original recording", click, user);
	obs_properties_add_text(advanced, "record_help",
		"Original received Remote Play video and audio. Excludes RTX enhancement and OBS overlays.", OBS_TEXT_INFO);
	obs_properties_add_group(list, "advanced_settings", "Advanced settings", OBS_GROUP_NORMAL, advanced);

	if (user) {
		auto &source = *static_cast<Source *>(user);
		auto *settings = obs_source_get_settings(source.obs);
		refresh(list, source, settings);
		obs_data_release(settings);
	}
	return list;
}

obs_source_info source_info{};
}

bool obs_module_load()
{
	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
		return false;
	if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
		curl_global_cleanup();
		return false;
	}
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
