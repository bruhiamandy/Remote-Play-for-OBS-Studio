// SPDX-License-Identifier: AGPL-3.0-only
#include "session.hpp"
#include "psn.hpp"

#include <ws2tcpip.h>
#include <windows.h>
#include <wincred.h>
#include <util/platform.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <memory>
#include <type_traits>

using namespace std::chrono_literals;

namespace {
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
		psn::erase(request_.redirect);
		request_.pin = 0;
	}
	changed_.notify_all();
	worker_.join();
}

void Session::command(Action action, StreamSettings settings, uint32_t pin, std::string redirect)
{
	{
		std::lock_guard lock(mutex_);
		request_.action = action;
		phase_ = action == Action::connect ? Phase::connecting : Phase::working;
		request_.settings = std::move(settings);
		psn::erase(request_.redirect);
		request_.redirect = std::move(redirect);
		request_.pin = pin;
		++revision_;
	}
	changed_.notify_all();
}

void Session::set_status(std::string text)
{
	{
		std::lock_guard lock(mutex_);
		status_ = std::move(text);
	}
	obs_source_update_properties(source_);
}

bool Session::paired(const std::string &profile)
{
	const auto name = psn::credential_name(profile);
	PCREDENTIALW stored = nullptr;
	if (name.empty() || !CredReadW(name.c_str(), CRED_TYPE_GENERIC, 0, &stored))
		return false;
	const bool valid = stored->CredentialBlobSize == sizeof(Credentials);
	if (stored->CredentialBlob)
		SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
	CredFree(stored);
	return valid;
}

std::vector<std::pair<std::string, std::string>> Session::discovered()
{
	std::lock_guard lock(mutex_);
	return discovered_;
}

void Session::toggle_recording(const std::string &path)
{
	if (media_.recorder.active())
		media_.recorder.stop();
	else if (phase_ == Phase::connecting)
		media_.recorder.start(path);
}

std::string Session::status()
{
	std::lock_guard lock(mutex_);
	const auto width = media_.width.load();
	const auto height = media_.height.load();
	const auto start = started_.load();
	auto recording = media_.recorder.status();
	if (!recording.empty())
		recording.insert(0, "\n");
	if (!width || !height || !start)
		return status_ + "\n" + vsr_status(media_.enhancement) + recording;
	const auto seconds = std::max(0.001, static_cast<double>(os_gettime_ns() - start) / 1e9);
	const auto kbps = static_cast<unsigned>(static_cast<double>(media_.received_bytes.load()) * 0.008 / seconds);
	return status_ + "\nReceived " + std::to_string(width) + " × " + std::to_string(height) + " " +
	       (codec_ == CHIAKI_CODEC_H265 ? "HEVC" : "H.264") + " • " + std::to_string(kbps) + " kbps average\n" +
	       std::to_string(media_.received_frames.load()) + " decoded • " +
	       std::to_string(media_.lost_frames.load()) + " lost • " +
	       std::to_string(media_.damaged_frames.load()) + " damaged or waiting for keyframe • " +
	       std::to_string(media_.fec_failures.load()) + " FEC failures\n" +
	       (media_.hardware_output ? "D3D11 decode" : "software decode") + "\n" +
	       std::to_string(media_.presentation_drops.load()) + " stale presentation frames • " +
	       std::to_string(media_.queue_us.load()) + " µs latest queue delay\n" +
	       std::to_string(media_.output_width.load()) + " × " + std::to_string(media_.output_height.load()) +
	       " output • " + vsr_status(media_.enhancement) +
	       (media_.enhancement == VsrState::active ? " • " + std::to_string(media_.processing_us.load()) + " µs latest processing" : "") + recording;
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
			request = std::move(request_);
			psn::erase(request_.redirect);
			request_.pin = 0;
		}

		if (request.action == Action::disconnect) {
			media_.recorder.stop();
			set_status("Disconnected");
		} else if (request.action == Action::scan) {
			scan(handled);
		} else if (request.action == Action::sign_in) {
			psn::Account account;
			set_status("Completing PlayStation sign-in");
			const auto canceled = [&] { return interrupted(handled, 0ms); };
			if (psn::authenticate(request.redirect, account, canceled) && !canceled() &&
			    psn::save_account(request.settings.profile, account))
				set_status("Signed in. Select your console and enter its Link Device PIN.");
			else if (!canceled())
				set_status("PlayStation sign-in failed. Open sign-in again and paste the full new redirect URL.");
		} else if (!local_address(request.settings.address) &&
			   (request.action != Action::connect || !request.settings.allow_psn)) {
			set_status("Enter a console IPv4 address or use Discover.");
		} else if (auto name = psn::credential_name(request.settings.profile); name.empty()) {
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
			if (request.action == Action::wake && valid)
				wake(request.settings, keys);
			else if (request.action == Action::connect && (valid || request.settings.allow_psn))
				connect(request.settings, valid ? &keys : nullptr, handled);
			else
				set_status("Pair this profile before connecting or waking.");
			SecureZeroMemory(&keys, sizeof(keys));
		}
		psn::erase(request.redirect);
		request.pin = 0;
		{
			std::lock_guard lock(mutex_);
			if (revision_ == handled)
				phase_ = Phase::idle;
		}
		obs_source_update_properties(source_);
	}
}

void Session::on_event(ChiakiEvent *event, void *user)
{
	auto &self = *static_cast<Session *>(user);
	switch (event->type) {
	case CHIAKI_EVENT_CONNECTED:
		self.connected_ = true;
		self.set_status("Connected to console");
		blog(LOG_INFO, "[obs-ps5-remoteplay] Console session connected");
		break;
	case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
		self.needs_pin_ = true;
		break;
	case CHIAKI_EVENT_VIDEO_FEC_FAILURE:
		++self.media_.fec_failures;
		self.media_.waiting_for_key = true;
		self.media_.recorder.discontinuity();
		break;
	case CHIAKI_EVENT_QUIT:
		self.connected_ = false;
		if (event->quit.reason != CHIAKI_QUIT_REASON_STOPPED)
			self.set_status(chiaki_quit_reason_string(event->quit.reason));
		self.quit_ = true;
		break;
	default:
		break;
	}
}

ChiakiHolepunchSession Session::prepare_remote(const StreamSettings &settings, ChiakiConnectInfo &info, uint64_t revision)
{
	set_status("Signing in for PSN Remote Play");
	psn::Account account;
	const auto canceled = [&] { return interrupted(revision, 0ms); };
	if (!psn::get_account(settings.profile, account) || !psn::renew(account, canceled)) {
		if (!canceled())
			set_status("PSN sign-in expired or unavailable. Use a new credential profile to sign in again.");
		return nullptr;
	}
	if (!psn::save_account(settings.profile, account) || canceled())
		return nullptr;

	ChiakiHolepunchDeviceInfo *devices = nullptr;
	size_t count = 0;
	if (chiaki_holepunch_list_devices(account.access.c_str(), CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5, &devices,
					&count, &log_) != CHIAKI_ERR_SUCCESS) {
		set_status("Could not retrieve PS5 consoles from PSN");
		return nullptr;
	}
	std::array<uint8_t, 32> device_uid{};
	unsigned matches = 0;
	for (size_t i = 0; i < count; ++i) {
		const auto &device = devices[i];
		const std::string_view name(device.device_name, strnlen(device.device_name, sizeof(device.device_name)));
		if (device.remoteplay_enabled && (settings.psn_console.empty() || settings.psn_console == name)) {
			std::copy(std::begin(device.device_uid), std::end(device.device_uid), device_uid.begin());
			++matches;
		}
	}
	chiaki_holepunch_free_device_list(&devices);
	if (canceled())
		return nullptr;
	if (matches != 1) {
		set_status(matches ? "Multiple PS5 consoles found. Enter the console's exact name in Advanced settings."
				   : "No matching PS5 has Remote Play enabled on this PSN account.");
		return nullptr;
	}

	auto handle = chiaki_holepunch_session_init(account.access.c_str(), &log_);
	if (!handle) {
		set_status("Could not initialize PSN Remote Play");
		return nullptr;
	}
	std::unique_ptr<std::remove_pointer_t<ChiakiHolepunchSession>, decltype(&chiaki_holepunch_session_fini)>
		remote(handle, chiaki_holepunch_session_fini);
	set_status("Connecting via PlayStation Network");
	bool prepared = false;
	{
		std::jthread watch([&](std::stop_token stop) {
			while (!stop.stop_requested()) {
				if (interrupted(revision, 100ms)) {
					chiaki_holepunch_main_thread_cancel(handle, true);
					return;
				}
			}
		});
		prepared = !canceled() &&
			   chiaki_holepunch_upnp_discover(handle) == CHIAKI_ERR_SUCCESS &&
			   chiaki_holepunch_session_create(handle) == CHIAKI_ERR_SUCCESS &&
			   holepunch_session_create_offer(handle) == CHIAKI_ERR_SUCCESS &&
			   chiaki_holepunch_session_start(handle, device_uid.data(), CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5) == CHIAKI_ERR_SUCCESS &&
			   chiaki_holepunch_session_punch_hole(handle, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL) == CHIAKI_ERR_SUCCESS;
	}
	if (!prepared || canceled()) {
		if (!canceled())
			set_status("Could not establish a PSN-assisted connection to the console");
		return nullptr;
	}

	std::memcpy(info.psn_account_id, &account.id, sizeof(info.psn_account_id));
	return remote.release();
}

void Session::connect(const StreamSettings &settings, const Credentials *keys, uint64_t revision)
{
	ChiakiCodec preferred = settings.hevc ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
	const bool can_lan = keys && local_address(settings.address);
	unsigned lan_failures = 0;
	for (int attempt = 0; attempt < 4; ++attempt) {
		ChiakiConnectInfo info{};
		info.ps5 = true;
		const bool use_lan = can_lan && (!settings.allow_psn || lan_failures < 2);
		if (use_lan) {
			info.host = settings.address.c_str();
			std::memcpy(info.regist_key, keys->registration, sizeof(info.regist_key));
			std::memcpy(info.morning, keys->key, sizeof(info.morning));
		} else {
			info.holepunch_session = prepare_remote(settings, info, revision);
			if (!info.holepunch_session) {
				media_.recorder.stop();
				return;
			}
		}
		chiaki_connect_video_profile_preset(&info.video_profile,
			static_cast<ChiakiVideoResolutionPreset>(settings.resolution), static_cast<ChiakiVideoFPSPreset>(settings.fps));
		info.video_profile.codec = preferred;
		if (settings.bitrate)
			info.video_profile.bitrate = settings.bitrate;
		blog(LOG_INFO, "[obs-ps5-remoteplay] Requesting %u fps at %u kbps",
		     info.video_profile.max_fps, info.video_profile.bitrate);
		info.video_profile_auto_downgrade = false;
		info.enable_idr_on_fec_failure = true;
		info.packet_loss_max = 0.05;
		codec_ = info.video_profile.codec;
		quit_ = needs_pin_ = connected_ = false;
		set_status(use_lan ? (attempt == 0 ? "Connecting over LAN" : "Reconnecting over LAN") : "Establishing PSN Remote Play");
		ChiakiSession session{};
		const auto init = chiaki_session_init(&session, &info, &log_);
		SecureZeroMemory(info.regist_key, sizeof(info.regist_key));
		SecureZeroMemory(info.morning, sizeof(info.morning));
		if (init != CHIAKI_ERR_SUCCESS) {
			if (use_lan)
				++lan_failures;
			set_status("Session initialization failed");
		} else {
			chiaki_session_set_event_cb(&session, on_event, this);
			const bool media_ready = media_.start(source_, &log_, session, settings.hardware);
			if (media_ready && !interrupted(revision, 0ms) && chiaki_session_start(&session) == CHIAKI_ERR_SUCCESS) {
				started_ = os_gettime_ns();
				uint64_t last_idr = 0;
				uint64_t next_report = started_.load() + 60'000'000'000;
				bool first_frame = true;
				std::string recording_status;
				VsrState enhancement = VsrState::off;
				while (!quit_ && !needs_pin_ && !interrupted(revision, 100ms)) {
					if (first_frame && media_.received_frames) {
						first_frame = false;
						blog(LOG_INFO, "[obs-ps5-remoteplay] Video %ux%u %s, %s",
							media_.width.load(), media_.height.load(),
							codec_ == CHIAKI_CODEC_H265 ? "HEVC" : "H.264",
							media_.hardware_output ? "D3D11 decode" : "software decode");
						obs_source_update_properties(source_);
					}
					auto next_recording_status = media_.recorder.status();
					if (recording_status != next_recording_status) {
						recording_status = std::move(next_recording_status);
						obs_source_update_properties(source_);
					}
					if (const auto state = media_.enhancement.load(); state != enhancement) {
						enhancement = state;
						blog(LOG_INFO, "[obs-ps5-remoteplay] %s", vsr_status(state));
						obs_source_update_properties(source_);
					}
					const auto now = os_gettime_ns();
					if (media_.received_frames && now >= next_report) {
						next_report = now + 60'000'000'000;
						blog(LOG_INFO, "[obs-ps5-remoteplay] Video totals: %llu presented, %llu lost, "
						     "%llu damaged, %llu stale, %llu us last processing, %llu us last queue delay",
						     static_cast<unsigned long long>(media_.received_frames.load()),
						     static_cast<unsigned long long>(media_.lost_frames.load()),
						     static_cast<unsigned long long>(media_.damaged_frames.load()),
						     static_cast<unsigned long long>(media_.presentation_drops.load()),
						     static_cast<unsigned long long>(media_.processing_us.load()),
						     static_cast<unsigned long long>(media_.queue_us.load()));
					}
					if (connected_ && (media_.waiting_for_key || media_.recorder.needs_keyframe()) && now - last_idr >= 1'000'000'000) {
						last_idr = now;
						chiaki_session_request_idr(&session);
					}
				}
				if (!quit_ && session.holepunch_session)
					chiaki_holepunch_main_thread_cancel(session.holepunch_session, true);
				chiaki_session_stop(&session);
				chiaki_session_join(&session);
				connected_ = false;
			} else {
				set_status("Failed to start session or decoder");
			}
			media_.stop();
			if (!media_.received_frames)
				preferred = CHIAKI_CODEC_H264;
			if (use_lan)
				lan_failures = media_.received_frames ? 0 : lan_failures + 1;
			chiaki_session_fini(&session);
			SecureZeroMemory(&session, sizeof(session));
			started_ = 0;
			obs_source_output_video(source_, nullptr);
		}
		if (needs_pin_) {
			set_status("The console account requires a login passcode. Unlock the account on the console.");
			media_.recorder.stop();
			return;
		}
		if (attempt == 3 || interrupted(revision, std::chrono::seconds(1 << attempt))) {
			media_.recorder.stop();
			return;
		}
	}
}

void Session::on_paired(ChiakiRegistEvent *event, void *user)
{
	auto &pairing = *static_cast<Pairing *>(user);
	switch (event->type) {
	case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS: {
		auto name = psn::credential_name(pairing.profile);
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
		pairing.owner->set_status("Pairing failed. Check that the signed-in account matches the PS5 user and retry with a new Link Device PIN.");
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
	psn::Account account;
	if (!psn::get_account(request.settings.profile, account)) {
		set_status("Sign in to PlayStation before pairing.");
		return;
	}
	static_assert(sizeof(account.id) == sizeof(info.psn_account_id));
	std::memcpy(info.psn_account_id, &account.id, sizeof(info.psn_account_id));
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
	if (discovery.hosts.size() < 32 && std::none_of(discovery.hosts.begin(), discovery.hosts.end(),
		[&](const auto &entry) { return entry.second == host->host_addr; })) {
		const char *name = host->host_name && *host->host_name ? host->host_name : "PS5";
		discovery.hosts.emplace_back(std::string(name) + " (" + host->host_addr + ")", host->host_addr);
	}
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
		std::lock_guard lock(mutex_);
		discovered_ = std::move(found.hosts);
		status_ = discovered_.empty() ? "No PS5 answered LAN discovery" : "Select your PS5 from the discovered consoles.";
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
