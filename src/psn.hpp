// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace psn {
struct Account {
	uint64_t id{};
	std::string access;
	std::string refresh;
	~Account();
};

std::string login_url();
std::wstring credential_name(const std::string &profile);
bool get_account(const std::string &profile, Account &account);
bool save_account(const std::string &profile, const Account &account);
bool authenticate(const std::string &redirect, Account &account, const std::function<bool()> &canceled);
bool renew(Account &account, const std::function<bool()> &canceled);
void erase(std::string &text);
}
