// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <winsock2.h>
#include <chiaki/discovery.h>
#include "media.hpp"

#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct StreamSettings {
	std::string address;
	std::string profile;
	int resolution = CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
	int fps = 60;
	int bitrate = 0;
	bool hevc = true;
	bool hardware = true;
	bool allow_psn = false;
	std::string psn_console;
};

enum class Action { disconnect, connect, pair, scan, wake, sign_in };
enum class Phase { idle, working, connecting };

class Session {
public:
	explicit Session(obs_source_t *source);
	~Session();

	void command(Action action, StreamSettings settings = {}, uint32_t pin = 0, std::string redirect = {});
	std::string status();
	Phase phase() const { return phase_; }
	static bool paired(const std::string &profile);
	bool recording() { return media_.recorder.active(); }
	void toggle_recording(const std::string &path);
	void set_vsr(unsigned height, unsigned quality) { media_.set_vsr(height, quality); }
	std::vector<std::pair<std::string, std::string>> discovered();

private:
	struct Request {
		Action action = Action::disconnect;
		StreamSettings settings;
		std::string redirect;
		uint32_t pin{};
	};
	struct Credentials {
		char registration[CHIAKI_SESSION_AUTH_SIZE];
		uint8_t key[CHIAKI_HANDSHAKE_KEY_SIZE];
	};
	struct Pairing {
		Session *owner;
		const std::string &profile;
		std::atomic<bool> done{};
	};
	struct Discovery {
		std::mutex mutex;
		std::vector<std::pair<std::string, std::string>> hosts;
	};

	void run();
	void set_status(std::string text);
	bool interrupted(uint64_t revision, std::chrono::milliseconds timeout);
	void connect(const StreamSettings &settings, const Credentials *keys, uint64_t revision);
	ChiakiHolepunchSession prepare_remote(const StreamSettings &settings, ChiakiConnectInfo &info, uint64_t revision);
	void pair(const Request &request, uint64_t revision);
	void scan(uint64_t revision);
	void wake(const StreamSettings &settings, const Credentials &keys);
	static void on_event(ChiakiEvent *event, void *user);
	static void on_paired(ChiakiRegistEvent *event, void *user);
	static void on_discovered(ChiakiDiscoveryHost *host, void *user);

	obs_source_t *source_;
	ChiakiLog log_{};
	Media media_;
	std::atomic<Phase> phase_{Phase::idle};
	std::atomic<bool> quit_{};
	std::atomic<bool> connected_{};
	std::atomic<bool> needs_pin_{};
	std::atomic<ChiakiCodec> codec_{CHIAKI_CODEC_H264};
	std::atomic<uint64_t> started_{};
	std::mutex mutex_;
	std::condition_variable changed_;
	Request request_;
	uint64_t revision_{};
	bool closing_{};
	std::string status_{"Disconnected"};
	std::vector<std::pair<std::string, std::string>> discovered_;
	std::thread worker_;
};
