/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// A local STUN/TURN server for the RFC story tests, backed by the libjuice server

#pragma once

#include "harness.hpp"

#if RTC_STORY_JUICE_SERVER
#include <juice/juice.h>
#endif

namespace story {

inline void requireIceServer() {
#if !RTC_STORY_JUICE_SERVER
	throw Skip("the local STUN/TURN server needs the libjuice backend");
#endif
}

#if RTC_STORY_JUICE_SERVER

// With credentials, the server also acts as a TURN server
class IceServerProcess {
public:
	explicit IceServerProcess(std::optional<std::pair<string, string>> credentials = std::nullopt)
	    : mCredentials(std::move(credentials)) {
		juice_server_credentials_t creds{};
		juice_server_config_t config{};
		if (mCredentials) {
			creds = {mCredentials->first.c_str(), mCredentials->second.c_str(), 8};
			config.credentials = &creds;
			config.credentials_count = 1;
			config.max_allocations = 8;
		}
		config.bind_address = "127.0.0.1";
		config.external_address = "127.0.0.1";
		config.realm = "story";
		if (!(mServer = juice_server_create(&config)))
			throw std::runtime_error("Unable to start the local STUN/TURN server");
	}

	~IceServerProcess() { juice_server_destroy(mServer); }

	IceServerProcess(const IceServerProcess &) = delete;

	rtc::IceServer stun() const { return rtc::IceServer("127.0.0.1", port()); }

	rtc::IceServer turn(const string &user, const string &pass) const {
		return rtc::IceServer("127.0.0.1", port(), user, pass, rtc::IceServer::RelayType::TurnUdp);
	}

private:
	uint16_t port() const { return juice_server_get_port(mServer); }

	std::optional<std::pair<string, string>> mCredentials;
	juice_server_t *mServer = nullptr;
};

#endif

} // namespace story
