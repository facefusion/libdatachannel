/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// A local STUN/TURN server for the RFC story tests, backed by the libjuice server

#pragma once

#include "story.hpp"

#if RTC_STORY_JUICE_SERVER

#include <juice/juice.h>

namespace story {

class IceServerProcess {
public:
	// With credentials, the server also acts as a TURN server
	explicit IceServerProcess(std::optional<std::pair<string, string>> credentials = std::nullopt) {
		juice_server_credentials_t creds{};
		juice_server_config_t config{};
		if (credentials) {
			mUser = credentials->first;
			mPass = credentials->second;
			creds.username = mUser.c_str();
			creds.password = mPass.c_str();
			creds.allocations_quota = 8;
			config.credentials = &creds;
			config.credentials_count = 1;
			config.max_allocations = 8;
		}
		config.bind_address = "127.0.0.1";
		config.external_address = "127.0.0.1";
		config.port = 0;
		config.relay_port_range_begin = 0;
		config.relay_port_range_end = 0;
		config.realm = "story";
		mServer = juice_server_create(&config);
		if (!mServer)
			throw std::runtime_error("Unable to start the local STUN/TURN server");
	}

	~IceServerProcess() { juice_server_destroy(mServer); }

	IceServerProcess(const IceServerProcess &) = delete;

	uint16_t port() const { return juice_server_get_port(mServer); }

	rtc::IceServer stun() const { return rtc::IceServer("127.0.0.1", port()); }

	rtc::IceServer turn(const string &user, const string &pass) const {
		return rtc::IceServer("127.0.0.1", port(), user, pass, rtc::IceServer::RelayType::TurnUdp);
	}

private:
	juice_server_t *mServer = nullptr;
	string mUser, mPass;
};

} // namespace story

#endif

namespace story {

inline void requireIceServer() {
#if !RTC_STORY_JUICE_SERVER
	throw Skip("the local STUN/TURN server needs the libjuice backend");
#endif
}

} // namespace story
