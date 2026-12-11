/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8835: Transports for WebRTC (IPv6 support)

#include "helpers/peers.hpp"

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc8835_ipv6_only() {
	return run("RFC 8835", "Two peers connect over IPv6 only", [](Story &s) {
		Peers peers;
		peers.config1.bindAddress = "::1";
		peers.config2.bindAddress = "::1";
		peers.create();
		s.given("two peers bound to the IPv6 loopback address");
		shared_ptr<DataChannel> remote;
		mutex m;
		peers.pc2->onDataChannel([&](shared_ptr<DataChannel> dc) {
			lock_guard lock(m);
			remote = dc;
		});
		s.when("they connect");
		auto local = peers.pc1->createDataChannel("v6");
		bool open = waitFor([&] {
			lock_guard lock(m);
			return remote && remote->isOpen() && local->isOpen();
		});
		s.then("they gather IPv6 candidates and a data channel opens");
		bool v6 = !peers.localCandidates(1).empty();
		for (auto c : peers.localCandidates(1)) {
			c.resolve();
			if (c.family() != Candidate::Family::Ipv6)
				v6 = false;
		}
		s.expect(v6, "3.2", "IPv6 host candidates are gathered");
		s.expect(open, "3.2", "the session is established over IPv6");
		auto addr = peers.pc1->remoteAddress();
		s.expect(addr && addr->find("::1") != string::npos, "3.2",
		         "the remote address is the IPv6 loopback");
	});
}

TestResult test_rfc8835_ipv6_candidate_syntax() {
	return run("RFC 8835", "IPv6 candidates are parsed and serialized", [](Story &s) {
		s.given("an IPv6 host candidate line");
		Candidate c("candidate:1 1 UDP 2122317823 2001:db8::1 50000 typ host", "0");
		s.when("it is resolved");
		c.resolve(Candidate::ResolveMode::Simple);
		s.then("its family, address and port are those of the IPv6 address");
		s.expect(c.isResolved(), "3.2", "an IPv6 literal resolves without DNS");
		s.expect(c.family() == Candidate::Family::Ipv6, "3.2", "the family is IPv6");
		s.expect(c.address() == "2001:db8::1" && c.port() == 50000, "3.2",
		         "the address and port are preserved");
		s.expect(string(c).find("2001:db8::1 50000") != string::npos, "3.2",
		         "the candidate serializes back with the IPv6 address");
	});
}
