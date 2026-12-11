/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8489: Session Traversal Utilities for NAT (STUN)

#include "helpers/encoding.hpp"
#include "helpers/iceserver.hpp"
#include "helpers/peers.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc8489_server_reflexive_candidate() {
	return run("RFC 8489", "A STUN server tells the peer its reflexive transport address", [](Story &s) {
		requireIceServer();
#if RTC_STORY_JUICE_SERVER
		IceServerProcess server;
		Peers peers;
		peers.config1.iceServers.push_back(server.stun());
		peers.config2.iceServers.push_back(server.stun());
		peers.create();
		s.given("a STUN server on 127.0.0.1 and two peers configured to use it");
		s.when("the peers gather candidates");
		auto dc = peers.pc1->createDataChannel("stun");
		waitFor([&] {
			return peers.pc1->gatheringState() == PeerConnection::GatheringState::Complete;
		});
		s.then("a server reflexive candidate is gathered from the Binding response");
		optional<Candidate> srflx;
		for (auto c : peers.localCandidates(1)) {
			c.resolve();
			if (c.type() == Candidate::Type::ServerReflexive)
				srflx = c;
		}
		s.expect(srflx.has_value(), "3",
		         "the Binding response's XOR-MAPPED-ADDRESS yields a server reflexive candidate");
		s.expect(srflx->address() == "127.0.0.1", "14.2",
		         "the reflexive address is the source address the server saw");
		s.expect(peers.waitConnected(), "3", "the peers still connect");
#endif
	});
}

TestResult test_rfc8489_message_format() {
	return run("RFC 8489", "Connectivity checks are well-formed STUN messages", [](Story &s) {
		requireSockets();
#if STORY_HAVE_SOCKETS
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		s.given("two peers connected through a tap");
		auto dc = peers.pc1->createDataChannel("stun");
		s.expect(peers.waitConnected(), "3", "the peers connect");
		this_thread::sleep_for(200ms);

		auto stun = tap.datagrams(Kind::Stun);
		s.then("every STUN message has the fixed header with the magic cookie");
		s.expect(!stun.empty(), "5", "STUN messages are seen on the wire");
		bool header = true, lengthOk = true, wellFormed = true;
		for (const auto &d : stun) {
			auto m = parseStun(d.data);
			if ((d.data[0] & 0xC0) != 0 || m.cookie != 0x2112A442)
				header = false;
			if (m.length != d.data.size() - 20 || (m.length % 4) != 0)
				lengthOk = false;
			if (!m.wellFormed)
				wellFormed = false;
		}
		s.expect(header, "5", "the two most significant bits are zero and the magic cookie is 0x2112A442");
		s.expect(lengthOk, "5", "the message length covers the attributes and is a multiple of 4");
		s.expect(wellFormed, "14", "attributes are padded to a multiple of 4 bytes");

		s.and_("every message ends with a correct FINGERPRINT after MESSAGE-INTEGRITY");
		bool fingerprintLast = true, fingerprintOk = true, integrityBefore = true;
		for (const auto &d : stun) {
			auto m = parseStun(d.data);
			if (m.attributes.empty() || m.attributes.back().first != 0x8028) {
				fingerprintLast = false;
				continue;
			}
			size_t offset = m.attributeOffsets.back();
			uint32_t expected = crc32(d.data.data(), offset) ^ 0x5354554E;
			if (be32(m.attributes.back().second.data()) != expected)
				fingerprintOk = false;
			// ICE uses short-term credentials on requests and success responses (RFC 8445 7.2),
			// indications (keepalives) are not authenticated (RFC 8445 11)
			bool authenticated = m.cls() == 0 || m.cls() == 2;
			if (authenticated &&
			    (m.attributes.size() < 2 || m.attributes[m.attributes.size() - 2].first != 0x0008))
				integrityBefore = false;
		}
		s.expect(fingerprintLast, "14.7", "FINGERPRINT is the last attribute");
		s.expect(fingerprintOk, "14.7", "FINGERPRINT is the CRC-32 of the message XOR 0x5354554E");
		s.expect(integrityBefore, "14.5",
		         "MESSAGE-INTEGRITY is present, and only FINGERPRINT follows it");

		s.and_("every success response answers a request with the same transaction ID");
		vector<vector<uint8_t>> requests;
		bool matched = true;
		for (const auto &d : stun) {
			auto m = parseStun(d.data);
			if (m.method() != 1)
				continue;
			if (m.cls() == 0)
				requests.push_back(m.transactionId);
			else if (m.cls() == 2 &&
			         find(requests.begin(), requests.end(), m.transactionId) == requests.end())
				matched = false;
		}
		s.expect(matched, "6.3", "responses carry the transaction ID of their request");
		bool xorMapped = true;
		for (const auto &d : stun) {
			auto m = parseStun(d.data);
			if (m.method() == 1 && m.cls() == 2 && !m.attribute(0x0020))
				xorMapped = false;
		}
		s.expect(xorMapped, "14.2", "Binding success responses carry XOR-MAPPED-ADDRESS");
#endif
	});
}

TestResult test_rfc8489_default_port() {
	return run("RFC 8489", "A STUN URI without a port uses 3478", [](Story &s) {
		s.given("the URI stun:stun.example.com");
		IceServer server("stun:stun.example.com");
		s.then("the server is a STUN server on port 3478");
		s.expect(server.type == IceServer::Type::Stun, "6.2", "the scheme selects STUN");
		s.expect(server.port == 3478, "6.2", "the default port is 3478");
	});
}
