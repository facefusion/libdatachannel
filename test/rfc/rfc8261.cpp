/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8261: Datagram Transport Layer Security (DTLS) Encapsulation of SCTP Packets

#include "helpers/encoding.hpp"
#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#if STORY_HAVE_SOCKETS

using namespace rtc;
using namespace std;
using namespace story;

namespace {

shared_ptr<DataChannel> openChannelThroughTap(Peers &peers, shared_ptr<DataChannel> &remote,
                                              mutex &m) {
	peers.pc2->onDataChannel([&remote, &m](shared_ptr<DataChannel> dc) {
		lock_guard lock(m);
		remote = dc;
	});
	auto local = peers.pc1->createDataChannel("sctp");
	waitFor([&] {
		lock_guard lock(m);
		return remote && remote->isOpen() && local->isOpen();
	});
	return local;
}

} // namespace

TestResult test_rfc8261_sctp_inside_dtls() {
	return run("RFC 8261", "SCTP packets only travel inside DTLS records", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		mutex m;
		shared_ptr<DataChannel> remote;
		s.given("two peers connected through a tap that records every UDP datagram");
		auto local = openChannelThroughTap(peers, remote, m);
		s.expect(remote && local->isOpen(), "3", "a data channel opens through the tap");

		const string marker = "RFC8261-PLAINTEXT-MARKER-0123456789";
		atomic<bool> received = false;
		remote->onMessage([&](message_variant msg) {
			if (holds_alternative<string>(msg) && get<string>(msg) == marker)
				received = true;
		});

		s.when("peer 1 sends a recognizable text message");
		local->send(marker);
		s.expect(waitFor([&] { return received.load(); }, 5s), "3", "the message is delivered");

		s.then("no datagram on the wire contains the message in the clear");
		bool leaked = false;
		size_t applicationRecords = 0;
		for (const auto &d : tap.datagrams()) {
			if (contains(d.data, toBytes(marker)))
				leaked = true;
			if (d.kind == Kind::Dtls && d.data[0] == 23)
				++applicationRecords;
		}
		s.expect(!leaked, "3", "SCTP packets are protected by DTLS, user data is never in clear");
		s.expect(applicationRecords > 0, "3",
		         "SCTP packets are carried as DTLS application data records");
		bool onlyKnown = true;
		for (const auto &d : tap.datagrams())
			if (d.kind != Kind::Dtls && d.kind != Kind::Stun)
				onlyKnown = false;
		s.expect(onlyKnown, "3", "without media, only STUN and DTLS are seen on the 5-tuple");
	});
}

TestResult test_rfc8261_path_mtu() {
	return run("RFC 8261", "No datagram exceeds the path MTU, large messages are split by SCTP", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.config1.mtu = 1200;
		peers.config2.mtu = 1200;
		peers.create();
		mutex m;
		shared_ptr<DataChannel> remote;
		s.given("two peers configured for a 1200 byte path MTU, connected through a tap");
		auto local = openChannelThroughTap(peers, remote, m);
		s.expect(remote && local->isOpen(), "5", "a data channel opens through the tap");

		binary big(64 * 1024, byte(0x5A));
		atomic<bool> received = false;
		remote->onMessage([&](message_variant msg) {
			if (holds_alternative<binary>(msg) && get<binary>(msg) == big)
				received = true;
		});

		s.when("peer 1 sends a 64 KiB message");
		local->send(big);
		s.expect(waitFor([&] { return received.load(); }, 10s), "5",
		         "the message is delivered intact");

		s.then("every UDP datagram fits the 1200 byte MTU with IPv4 and UDP headers");
		size_t largest = 0;
		for (const auto &d : tap.datagrams())
			largest = max(largest, d.data.size());
		cout << "    largest datagram: " << largest << " bytes" << endl;
		s.expect(largest <= 1200 - 20 - 8, "5",
		         "DTLS records are not fragmented at the IP layer, SCTP splits to fit the path MTU");
	});
}

#endif
