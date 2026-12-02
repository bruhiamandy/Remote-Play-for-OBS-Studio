// SPDX-License-Identifier: AGPL-3.0-only
#include "session.hpp"

#include <obs-module.h>
#include <windows.h>
#include <wincred.h>
#include <wincrypt.h>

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

void *create(obs_data_t *, obs_source_t *source)
{
	try {
		auto instance = std::make_unique<Source>(source);
		obs_source_set_async_unbuffered(source, true);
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
}

StreamSettings stream_settings(Source &source)
{
	auto *settings = obs_source_get_settings(source.obs);
	StreamSettings result;
	result.address = obs_data_get_string(settings, "address");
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

bool pair(Source &source)
{
	char account[CREDUI_MAX_USERNAME_LENGTH + 1]{};
	char pin[CREDUI_MAX_PASSWORD_LENGTH + 1]{};
	CREDUI_INFOA dialog{};
	dialog.cbSize = sizeof(dialog);
	dialog.hwndParent = GetActiveWindow();
	dialog.pszCaptionText = "Pair PlayStation Remote Play";
	dialog.pszMessageText = "Enter the 8-byte PSN account ID (Base64) as the username and the current Link Device PIN as the password.";
	BOOL save = FALSE;
	const auto result = CredUIPromptForCredentialsA(&dialog, "PlayStation Remote Play Pairing", nullptr, 0,
		account, sizeof(account), pin, sizeof(pin), &save,
		CREDUI_FLAGS_GENERIC_CREDENTIALS | CREDUI_FLAGS_DO_NOT_PERSIST |
		CREDUI_FLAGS_ALWAYS_SHOW_UI | CREDUI_FLAGS_EXCLUDE_CERTIFICATES);
	bool submitted = false;
	if (result == NO_ERROR) {
		uint8_t account_bytes[CHIAKI_PSN_ACCOUNT_ID_SIZE]{};
		DWORD length = sizeof(account_bytes);
		const char *end = pin + std::strlen(pin);
		uint32_t pin_value{};
		const auto parsed = std::from_chars(pin, end, pin_value);
		if (end - pin == 8 && parsed.ec == std::errc{} && parsed.ptr == end &&
		    CryptStringToBinaryA(account, 0, CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT, account_bytes, &length, nullptr, nullptr) &&
		    length == sizeof(account_bytes)) {
			source.session.command(Action::pair, stream_settings(source), account_bytes, pin_value);
			submitted = true;
		} else {
			source.prompt_error = "Enter a Base64 PSN account ID and the eight digits shown in Link Device.";
		}
		SecureZeroMemory(account_bytes, sizeof(account_bytes));
	}
	SecureZeroMemory(account, sizeof(account));
	SecureZeroMemory(pin, sizeof(pin));
	return submitted;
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
			pair(source);
		} else {
			const auto action = button == "connect" ? Action::connect : button == "discover" ? Action::scan :
				button == "wake" ? Action::wake : Action::disconnect;
			source.session.command(action, stream_settings(source));
		}
	}
	const auto status = source.prompt_error.empty() ? source.session.status() : source.prompt_error;
	obs_property_set_description(obs_properties_get(properties, "status"), status.c_str());
	return true;
}

obs_properties_t *properties(void *user)
{
	auto *list = obs_properties_create();
	obs_properties_add_text(list, "profile", "Credential profile", OBS_TEXT_DEFAULT);
	obs_properties_add_text(list, "address", "Console IPv4 address", OBS_TEXT_DEFAULT);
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
	source_info.get_defaults = defaults;
	source_info.get_properties = properties;
	obs_register_source(&source_info);
	blog(LOG_INFO, "[obs-ps5-remoteplay] Registered PlayStation Remote Play");
	return true;
}
