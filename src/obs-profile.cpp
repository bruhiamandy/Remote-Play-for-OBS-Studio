// SPDX-License-Identifier: AGPL-3.0-only
#include "obs-profile.hpp"

#include <obs-frontend-api.h>
#include <util/bmem.h>
#include <util/config-file.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

namespace obs_profile {
namespace {
constexpr int closest_fps(uint32_t num, uint32_t den)
{
	return den && static_cast<uint64_t>(num) < 45ULL * den ? 30 : 60;
}

static_assert(closest_fps(30000, 1001) == 30);
static_assert(closest_fps(50, 1) == 60);
static_assert(closest_fps(60000, 1001) == 60);
static_assert(closest_fps(120, 1) == 60);

int to_kbps(double value, std::string unit)
{
	unit.erase(std::remove_if(unit.begin(), unit.end(), [](unsigned char ch) { return std::isspace(ch); }), unit.end());
	std::transform(unit.begin(), unit.end(), unit.begin(),
		       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
	if (unit == "bps" || unit == "b/s" || unit == "bit/s")
		value /= 1000;
	else if (unit == "mbps" || unit == "mb/s" || unit == "mbit/s")
		value *= 1000;

	return std::isfinite(value) && value >= 1 && value <= std::numeric_limits<int>::max()
		? static_cast<int>(std::lround(value)) : 0;
}

std::string bitrate_units(const char *id)
{
	std::unique_ptr<obs_properties_t, decltype(&obs_properties_destroy)> properties(obs_get_encoder_properties(id),
										     obs_properties_destroy);
	auto *property = obs_properties_get(properties.get(), "bitrate");
	if (!property)
		return {};
	const auto type = obs_property_get_type(property);
	const char *units = type == OBS_PROPERTY_INT ? obs_property_int_suffix(property)
		: type == OBS_PROPERTY_FLOAT ? obs_property_float_suffix(property) : nullptr;
	return units ? units : "";
}
}

int source_fps()
{
	obs_video_info video{};
	return obs_get_video_info(&video) ? closest_fps(video.fps_num, video.fps_den) : 60;
}

bool supports_frame_generation()
{
	obs_video_info video{};
	if (!obs_get_video_info(&video) || !video.fps_den)
		return false;
	const auto num = static_cast<uint64_t>(video.fps_num);
	const auto den = static_cast<uint64_t>(video.fps_den);
	return num == 60 * den || num * 1001 == 60'000 * den;
}

int streaming_bitrate_kbps()
{
	auto *config = obs_frontend_get_profile_config();
	if (!config)
		return 0;
	const char *mode = config_get_string(config, "Output", "Mode");
	if (!mode || std::string_view(mode) != "Advanced")
		return to_kbps(static_cast<double>(config_get_uint(config, "SimpleOutput", "VBitrate")), "kbps");

	const char *encoder = config_get_string(config, "AdvOut", "Encoder");
	if (!encoder || !*encoder)
		return 0;
	std::unique_ptr<obs_data_t, decltype(&obs_data_release)> settings(obs_encoder_defaults(encoder), obs_data_release);
	if (!settings)
		return 0;

	std::unique_ptr<char, decltype(&bfree)> directory(obs_frontend_get_current_profile_path(), bfree);
	if (directory) {
		const auto file = std::string(directory.get()) + "/streamEncoder.json";
		std::unique_ptr<obs_data_t, decltype(&obs_data_release)> saved(obs_data_create_from_json_file_safe(file.c_str(), "bak"),
									      obs_data_release);
		if (saved)
			obs_data_apply(settings.get(), saved.get());
	}
	if (obs_data_has_user_value(settings.get(), "bitrate_bps"))
		return to_kbps(obs_data_get_double(settings.get(), "bitrate_bps"), "bps");
	return to_kbps(obs_data_get_double(settings.get(), "bitrate"), bitrate_units(encoder));
}

}
