// SPDX-License-Identifier: AGPL-3.0-only
#include "session.hpp"

#include <ws2tcpip.h>
#include <windows.h>
#include <wincred.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

using namespace std::chrono_literals;

namespace {
std::wstring credential_name(const std::string &profile)
{
	if (profile.empty() || profile.size() > 64 ||
	    profile.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
		return {};
	return L"obs-ps5-remoteplay/" + std::wstring(profile.begin(), profile.end());
}

bool local_address(const std::string &address)
{
	in_addr parsed{};
	return InetPtonA(AF_INET, address.c_str(), &parsed) == 1;
}

// The upstream protocol log can include registration or authentication data.
void suppress_protocol_log(ChiakiLogLevel, const char *, void *) {}
}

Session::Session(obs_source_t *source) : source_(source)
{
	chiaki_log_init(&log_, 0, suppress_protocol_log, nullptr);
	worker_ = std::thread(&Session::run, this);
}

Session::~Session()
{
	{
		std::lock_guard lock(mutex_);
		closing_ = true;
		SecureZeroMemory(request_.account, sizeof(request_.account));
		request_.pin = 0;
	}
	changed_.notify_all();
	worker_.join();
}

void Session::command(Action action, StreamSettings settings, const uint8_t *account, uint32_t pin)
{
	{
		std::lock_guard lock(mutex_);
		request_.action = action;
		request_.settings = std::move(settings);
		SecureZeroMemory(request_.account, sizeof(request_.account));
		if (account)
			std::memcpy(request_.account, account, sizeof(request_.account));
		request_.pin = pin;
		++revision_;
	}
	changed_.notify_all();
}

void Session::set_status(std::string text)
{
	std::lock_guard lock(mutex_);
	status_ = std::move(text);
}

std::string Session::status()
{
	std::lock_guard lock(mutex_);
	const auto width = media_.width.load();
	const auto height = media_.height.load();
	const auto start = started_.load();
	if (!width || !height || !start)
		return status_;
	const auto seconds = std::max(0.001, static_cast<double>(os_gettime_ns() - start) / 1e9);
	const auto kbps = static_cast<unsigned>(static_cast<double>(media_.received_bytes.load()) * 0.008 / seconds);
	return status_ + "\nReceived " + std::to_string(width) + " × " + std::to_string(height) + " " +
	       (codec_ == CHIAKI_CODEC_H265 ? "HEVC" : "H.264") + " • " + std::to_string(kbps) + " kbps average\n" +
	       std::to_string(media_.received_frames.load()) + " decoded • " +
	       std::to_string(media_.lost_frames.load()) + " lost • " +
	       (media_.hardware_output ? "D3D11 decode" : "software decode");
}

bool Session::interrupted(uint64_t revision, std::chrono::milliseconds timeout)
{
	std::unique_lock lock(mutex_);
	return changed_.wait_for(lock, timeout, [&] { return closing_ || revision_ != revision; });
}

void Session::run()
{
	uint64_t handled = 0;
	for (;;) {
		Request request;
		{
			std::unique_lock lock(mutex_);
			changed_.wait(lock, [&] { return closing_ || revision_ != handled; });
			if (closing_)
				return;
			handled = revision_;
			request = request_;
			SecureZeroMemory(request_.account, sizeof(request_.account));
			request_.pin = 0;
		}

		if (request.action == Action::disconnect) {
			set_status("Disconnected");
		} else if (request.action == Action::scan) {
			scan(handled);
		} else if (!local_address(request.settings.address)) {
			set_status("Enter a console IPv4 address or use Discover.");
		} else if (auto name = credential_name(request.settings.profile); name.empty()) {
			set_status("Use 1–64 letters, digits, underscores or hyphens for the profile name.");
		} else if (request.action == Action::pair) {
			pair(request, handled);
		} else {
			PCREDENTIALW stored = nullptr;
			Credentials keys{};
			const bool found = CredReadW(name.c_str(), CRED_TYPE_GENERIC, 0, &stored);
			const bool valid = found && stored->CredentialBlobSize == sizeof(keys);
			if (valid)
				std::memcpy(&keys, stored->CredentialBlob, sizeof(keys));
			if (found) {
				if (stored->CredentialBlob)
					SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
				CredFree(stored);
			}
			if (!valid)
				set_status("Pair this profile before connecting or waking.");
			else if (request.action == Action::wake)
				wake(request.settings, keys);
			else
				connect(request.settings, keys, handled);
			SecureZeroMemory(&keys, sizeof(keys));
		}
		SecureZeroMemory(request.account, sizeof(request.account));
		request.pin = 0;
	}
}

void Session::on_event(ChiakiEvent *event, void *user)
{
	auto &self = *static_cast<Session *>(user);
	switch (event->type) {
	case CHIAKI_EVENT_CONNECTED:
		self.set_status("Connected to console");
		break;
	case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
		self.needs_pin_ = true;
		break;
	case CHIAKI_EVENT_QUIT:
		if (event->quit.reason != CHIAKI_QUIT_REASON_STOPPED)
			self.set_status(chiaki_quit_reason_string(event->quit.reason));
		self.quit_ = true;
		break;
	default:
		break;
	}
}

void Session::connect(const StreamSettings &settings, const Credentials &keys, uint64_t revision)
{
	for (int attempt = 0; attempt < 4; ++attempt) {
		ChiakiConnectInfo info{};
		info.ps5 = true;
		info.host = settings.address.c_str();
		std::memcpy(info.regist_key, keys.registration, sizeof(info.regist_key));
		std::memcpy(info.morning, keys.key, sizeof(info.morning));
		chiaki_connect_video_profile_preset(&info.video_profile,
			static_cast<ChiakiVideoResolutionPreset>(settings.resolution), static_cast<ChiakiVideoFPSPreset>(settings.fps));
		info.video_profile.codec = settings.hevc && attempt == 0 ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
		if (settings.bitrate)
			info.video_profile.bitrate = settings.bitrate;
		info.video_profile_auto_downgrade = false;
		info.enable_idr_on_fec_failure = true;
		info.packet_loss_max = 0.05;
		codec_ = info.video_profile.codec;
		quit_ = needs_pin_ = false;
		set_status(attempt == 0 ? "Connecting" : "Reconnecting");
		ChiakiSession session{};
		const auto init = chiaki_session_init(&session, &info, &log_);
		SecureZeroMemory(info.regist_key, sizeof(info.regist_key));
		SecureZeroMemory(info.morning, sizeof(info.morning));
		if (init != CHIAKI_ERR_SUCCESS) {
			set_status("Session initialization failed");
		} else {
			chiaki_session_set_event_cb(&session, on_event, this);
			const bool media_ready = media_.start(source_, &log_, session, settings.hardware);
			if (media_ready && !interrupted(revision, 0ms) && chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS) {
				started_ = os_gettime_ns();
				while (!quit_ && !needs_pin_ && !interrupted(revision, 100ms)) {}
				chiaki_session_stop(&session);
				chiaki_session_join(&session);
			} else {
				set_status("Failed to start session or decoder");
			}
			media_.stop();
			chiaki_session_fini(&session);
			SecureZeroMemory(&session, sizeof(session));
			started_ = 0;
			obs_source_output_video(source_, nullptr);
		}
		if (needs_pin_) {
			set_status("The console account requires a login passcode. Unlock the account on the console.");
			return;
		}
		if (attempt == 3 || interrupted(revision, std::chrono::seconds(1 << attempt)))
			return;
	}
}

void Session::on_paired(ChiakiRegistEvent *event, void *user)
{
	auto &pairing = *static_cast<Pairing *>(user);
	switch (event->type) {
	case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS: {
		auto name = credential_name(pairing.profile);
		Credentials keys{};
		std::memcpy(keys.registration, event->registered_host->rp_regist_key, sizeof(keys.registration));
		std::memcpy(keys.key, event->registered_host->rp_key, sizeof(keys.key));
		CREDENTIALW credential{};
		credential.Type = CRED_TYPE_GENERIC;
		credential.TargetName = name.data();
		credential.CredentialBlobSize = sizeof(keys);
		credential.CredentialBlob = reinterpret_cast<BYTE *>(&keys);
		credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
		const bool saved = CredWriteW(&credential, 0);
		SecureZeroMemory(&keys, sizeof(keys));
		pairing.owner->set_status(saved ? "Paired. Select Connect." : "Pairing completed but Windows could not save the profile.");
		break;
	}
	case CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED:
		pairing.owner->set_status("Pairing canceled");
		break;
	default:
		pairing.owner->set_status("Pairing failed. Check the PSN account ID and current pairing PIN.");
		break;
	}
	pairing.done = true;
}

void Session::pair(const Request &request, uint64_t revision)
{
	ChiakiRegistInfo info{};
	info.target = CHIAKI_TARGET_PS5_1;
	info.host = request.settings.address.c_str();
	info.pin = request.pin;
	std::memcpy(info.psn_account_id, request.account, sizeof(info.psn_account_id));
	ChiakiRegist registration{};
	Pairing pairing{this, request.settings.profile};
	set_status("Pairing with console");
	const auto result = chiaki_regist_start(&registration, &log_, &info, on_paired, &pairing);
	SecureZeroMemory(&info, sizeof(info));
	if (result != CHIAKI_ERR_SUCCESS) {
		set_status("Could not start pairing");
		return;
	}
	while (!pairing.done && !interrupted(revision, 100ms)) {}
	if (!pairing.done)
		chiaki_regist_stop(&registration);
	chiaki_regist_fini(&registration);
	SecureZeroMemory(&registration, sizeof(registration));
}

void Session::on_discovered(ChiakiDiscoveryHost *host, void *user)
{
	if (!chiaki_discovery_host_is_ps5(host) || !host->host_addr || !local_address(host->host_addr))
		return;
	auto &discovery = *static_cast<Discovery *>(user);
	std::lock_guard lock(discovery.mutex);
	const std::string entry = std::string(host->host_addr) + "\n";
	if (discovery.addresses.size() < 512 && discovery.addresses.find(entry) == std::string::npos)
		discovery.addresses += entry;
}

void Session::scan(uint64_t revision)
{
	set_status("Discovering PS5 consoles");
	ChiakiDiscovery discovery{};
	if (chiaki_discovery_init(&discovery, &log_, AF_INET) != CHIAKI_ERR_SUCCESS) {
		set_status("Could not open the discovery socket");
		return;
	}
	Discovery found;
	ChiakiDiscoveryThread receiver{};
	if (chiaki_discovery_thread_start(&receiver, &discovery, on_discovered, &found) == CHIAKI_ERR_SUCCESS) {
		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
		address.sin_addr.s_addr = INADDR_BROADCAST;
		char protocol[] = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;
		ChiakiDiscoveryPacket packet{CHIAKI_DISCOVERY_CMD_SRCH, protocol, 0};
		for (int i = 0; i < 3; ++i) {
			chiaki_discovery_send(&discovery, &packet, reinterpret_cast<sockaddr *>(&address), sizeof(address));
			if (interrupted(revision, 500ms))
				break;
		}
		chiaki_discovery_thread_stop(&receiver);
		set_status(found.addresses.empty() ? "No PS5 answered LAN discovery" : "PS5 addresses found\n" + found.addresses);
	} else {
		set_status("Could not start LAN discovery");
	}
	chiaki_discovery_fini(&discovery);
}

void Session::wake(const StreamSettings &settings, const Credentials &keys)
{
	uint64_t value = 0;
	const auto end = std::find(std::begin(keys.registration), std::end(keys.registration), '\0');
	const auto parsed = std::from_chars(keys.registration, end, value, 16);
	if (parsed.ec != std::errc{} || parsed.ptr != end) {
		set_status("Invalid registration key");
		return;
	}
	const auto sent = chiaki_discovery_wakeup(&log_, nullptr, settings.address.c_str(), value, true);
	set_status(sent == CHIAKI_ERR_SUCCESS ? "Wake sent. Select Connect when the console is ready." : "Wake failed");
}
