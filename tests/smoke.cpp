// SPDX-License-Identifier: AGPL-3.0-only
#include <obs.h>
#include <obs-frontend-api.h>

#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
	if (argc != 3 || !obs_startup("en-US", nullptr, nullptr))
		return 1;
	// Link and load the same frontend API as OBS Studio. This harness has no active profile.
	if (obs_frontend_get_profile_config()) {
		obs_shutdown();
		return 1;
	}

	obs_module_t *module = nullptr;
	if (obs_open_module(&module, argv[1], argv[2]) != MODULE_SUCCESS || !obs_init_module(module)) {
		obs_shutdown();
		return 2;
	}

	bool passed = true;
	for (int i = 0; i < 10 && passed; ++i) {
		auto *settings = obs_data_create();
		const bool fast_monitor = i % 2 == 0;
		obs_data_set_bool(settings, "low_latency_monitor", fast_monitor);
		auto *source = obs_source_create("ps5_remote_play", "Remote Play smoke test", settings, nullptr);
		obs_data_release(settings);
		if (!source) {
			passed = false;
			break;
		}
		auto *properties = obs_source_properties(source);
		auto *connection = obs_properties_get(properties, "connection");
		passed = connection && obs_source_async_decoupled(source) == fast_monitor &&
			 std::strcmp(obs_property_description(connection), "Discover consoles") == 0;
		// Interrupt discovery immediately while OBS destroys the source asynchronously.
		passed = passed && obs_property_button_clicked(connection, source) &&
			 std::strcmp(obs_property_description(connection), "Cancel") == 0;
		obs_properties_destroy(properties);
		obs_source_release(source);
		obs_wait_for_destroy_queue();
	}

	obs_shutdown();
	std::puts(passed ? "Remote Play module load and repeated teardown passed" : "Remote Play smoke test failed");
	return passed ? 0 : 3;
}
