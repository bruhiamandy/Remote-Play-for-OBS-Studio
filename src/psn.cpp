// SPDX-License-Identifier: AGPL-3.0-only
#include "psn.hpp"
#include "psn-client.h"

#include <winsock2.h>
#include <windows.h>
#include <wincred.h>
#include <chiaki/remote/holepunch.h>
#include <curl/curl.h>
#include <json-c/json.h>

#include <charconv>
#include <cstring>
#include <memory>
#include <string_view>

namespace psn {
namespace {
constexpr char token_url[] = "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token";
constexpr std::string_view redirect_prefix = "https://remoteplay.dl.playstation.net/remoteplay/redirect";
constexpr char scope[] = "psn%3Aclientapp%20referenceDataService%3AcountryConfig.read%20"
	"pushNotification%3AwebSocket.desktop.connect%20sessionManager%3AremotePlaySession.system.update";

struct Response {
	std::string body;
	~Response() { erase(body); }
};

size_t receive(char *data, size_t size, size_t count, void *user)
{
	auto &body = static_cast<Response *>(user)->body;
	const size_t bytes = size * count;
	if (bytes > 65536 - body.size())
		return 0;
	try {
		body.append(data, bytes);
		return bytes;
	} catch (...) {
		return 0;
	}
}

int cancel(void *user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
	return (*static_cast<const std::function<bool()> *>(user))() ? 1 : 0;
}

bool request(CURL *curl, const std::string &url, const std::string *body, Response &response,
	     const std::function<bool()> &canceled)
{
	curl_easy_reset(curl);
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
	curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
	curl_easy_setopt(curl, CURLOPT_USERNAME, REMOTEREC_PSN_ID);
	curl_easy_setopt(curl, CURLOPT_PASSWORD, REMOTEREC_PSN_CLIENT);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 4000L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel);
	curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &canceled);
	if (body)
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body->c_str());

	long status = 0;
	return curl_easy_perform(curl) == CURLE_OK && curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK &&
	       status == 200;
}

std::string read_field(const std::string &body, const char *name)
{
	std::unique_ptr<json_object, decltype(&json_object_put)> parsed(json_tokener_parse(body.c_str()), json_object_put);
	json_object *value = nullptr;
	if (!parsed || !json_object_object_get_ex(parsed.get(), name, &value) || !json_object_is_type(value, json_type_string))
		return {};
	return json_object_get_string(value);
}

bool exchange(std::string body, Account &account, bool inspect, const std::function<bool()> &canceled)
{
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
	body += "&scope=";
	body += scope;
	body += "&redirect_uri=";
	body += redirect_prefix;
	Response token;
	const bool ok = curl && request(curl.get(), token_url, &body, token, canceled);
	erase(body);
	if (!ok)
		return false;

	erase(account.access);
	account.access = read_field(token.body, "access_token");
	if (auto refresh = read_field(token.body, "refresh_token"); !refresh.empty()) {
		erase(account.refresh);
		account.refresh = std::move(refresh);
	}
	if (account.access.empty() || account.refresh.empty())
		return false;
	if (!inspect)
		return true;

	std::unique_ptr<char, decltype(&curl_free)> escaped(curl_easy_escape(curl.get(), account.access.c_str(), 0), curl_free);
	if (!escaped)
		return false;
	std::string url = std::string(token_url) + "/" + escaped.get();
	Response account_data;
	const bool got_user = request(curl.get(), url, nullptr, account_data, canceled);
	erase(url);
	if (!got_user)
		return false;
	const auto id = read_field(account_data.body, "user_id");
	const char *end = id.data() + id.size();
	const auto parsed = std::from_chars(id.data(), end, account.id);
	return parsed.ec == std::errc{} && parsed.ptr == end && account.id != 0;
}
}

void erase(std::string &text)
{
	if (!text.empty())
		SecureZeroMemory(text.data(), text.size());
	text.clear();
}

Account::~Account()
{
	erase(access);
	erase(refresh);
}

std::string login_url()
{
	size_t size = CHIAKI_DUID_STR_SIZE;
	char duid[CHIAKI_DUID_STR_SIZE]{};
	if (chiaki_holepunch_generate_client_device_uid(duid, &size) != CHIAKI_ERR_SUCCESS)
		return {};
	return std::string("https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?"
			   "service_entity=urn:service-entity:psn&response_type=code&client_id=" REMOTEREC_PSN_ID
			   "&redirect_uri=") + redirect_prefix.data() + "&scope=" + scope +
	       "&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay"
	       "&prompt=always&PlatformPrivacyWs1=minimal&duid=" + duid;
}

std::wstring credential_name(const std::string &profile)
{
	if (profile.empty() || profile.size() > 64 ||
	    profile.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos)
		return {};
	return L"obs-ps5-remoteplay/" + std::wstring(profile.begin(), profile.end());
}

bool get_account(const std::string &profile, Account &account)
{
	const auto name = credential_name(profile);
	if (name.empty())
		return false;
	PCREDENTIALW stored = nullptr;
	if (!CredReadW((name + L"/psn").c_str(), CRED_TYPE_GENERIC, 0, &stored))
		return false;
	if (stored->CredentialBlobSize > sizeof(account.id)) {
		std::memcpy(&account.id, stored->CredentialBlob, sizeof(account.id));
		account.refresh.assign(reinterpret_cast<const char *>(stored->CredentialBlob + sizeof(account.id)),
				       stored->CredentialBlobSize - sizeof(account.id));
	}
	if (stored->CredentialBlob)
		SecureZeroMemory(stored->CredentialBlob, stored->CredentialBlobSize);
	CredFree(stored);
	return account.id != 0;
}

bool save_account(const std::string &profile, const Account &account)
{
	auto name = credential_name(profile);
	if (name.empty() || !account.id || account.refresh.empty() ||
	    account.refresh.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE - sizeof(account.id))
		return false;
	name += L"/psn";
	uint8_t blob[CRED_MAX_CREDENTIAL_BLOB_SIZE]{};
	std::memcpy(blob, &account.id, sizeof(account.id));
	std::memcpy(blob + sizeof(account.id), account.refresh.data(), account.refresh.size());
	CREDENTIALW credential{};
	credential.Type = CRED_TYPE_GENERIC;
	credential.TargetName = name.data();
	credential.CredentialBlob = blob;
	credential.CredentialBlobSize = static_cast<DWORD>(sizeof(account.id) + account.refresh.size());
	credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
	const bool saved = CredWriteW(&credential, 0);
	SecureZeroMemory(blob, sizeof(blob));
	return saved;
}

bool authenticate(const std::string &redirect, Account &account, const std::function<bool()> &canceled)
{
	std::string_view url(redirect);
	if (!url.starts_with(redirect_prefix) || url.size() <= redirect_prefix.size() ||
	    url[redirect_prefix.size()] != '?')
		return false;
	url.remove_prefix(redirect_prefix.size() + 1);
	while (!url.empty()) {
		const auto end = url.find('&');
		const auto field = url.substr(0, end);
		if (field.starts_with("code=") && field.size() > 5 &&
		    field.substr(5).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~%+") == std::string_view::npos)
			return exchange("grant_type=authorization_code&" + std::string(field), account, true, canceled);
		if (end == std::string_view::npos)
			break;
		url.remove_prefix(end + 1);
	}
	return false;
}

bool renew(Account &account, const std::function<bool()> &canceled)
{
	std::unique_ptr<char, decltype(&curl_free)> escaped(curl_easy_escape(nullptr, account.refresh.c_str(), 0), curl_free);
	return escaped && exchange(std::string("grant_type=refresh_token&refresh_token=") + escaped.get(),
				   account, false, canceled);
}
}
