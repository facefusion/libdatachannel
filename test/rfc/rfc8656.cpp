/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8656: Traversal Using Relays around NAT (TURN)

#include "iceserver.hpp"

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc8656_relay_only() {
	return run("RFC 8656", "Two peers that may only use relays talk through a TURN server", [](Story &s) {
		requireIceServer();
#if RTC_STORY_JUICE_SERVER
		IceServerProcess server(make_pair(string("alice"), string("wonderland")));
		Peers peers;
		for (auto *c : {&peers.config1, &peers.config2}) {
			c->iceServers.push_back(server.turn("alice", "wonderland"));
			c->iceTransportPolicy = TransportPolicy::Relay;
		}
		peers.create();
		s.given("a TURN server and two peers restricted to relayed candidates");
		shared_ptr<DataChannel> remote;
		mutex m;
		peers.pc2->onDataChannel([&](shared_ptr<DataChannel> dc) {
			lock_guard lock(m);
			remote = dc;
		});
		s.when("they connect and peer 1 sends a message");
		auto local = peers.pc1->createDataChannel("relay");
		s.expect(peers.waitConnected(15s), "3", "the peers connect through the relay");
		waitFor([&] {
			lock_guard lock(m);
			return remote && remote->isOpen() && local->isOpen();
		});
		atomic<bool> received = false;
		remote->onMessage([&](message_variant) { received = true; });
		local->send("through the relay");

		s.then("only relayed candidates were signaled and the selected pair is relayed");
		bool onlyRelayed = !peers.localCandidates(1).empty();
		for (auto c : peers.localCandidates(1)) {
			c.resolve();
			if (c.type() != Candidate::Type::Relayed)
				onlyRelayed = false;
		}
		s.expect(onlyRelayed, "3.1", "the allocation provides a relayed transport address");
		Candidate localCandidate, remoteCandidate;
		peers.pc1->getSelectedCandidatePair(&localCandidate, &remoteCandidate);
		localCandidate.resolve();
		s.expect(localCandidate.type() == Candidate::Type::Relayed, "3.1",
		         "traffic flows through the relayed transport address");
		s.expect(waitFor([&] { return received.load(); }, 5s), "3.4",
		         "data is relayed between the peers");
#endif
	});
}

TestResult test_rfc8656_wrong_credentials() {
	return run("RFC 8656", "A TURN server refuses an allocation with wrong credentials", [](Story &s) {
		requireIceServer();
#if RTC_STORY_JUICE_SERVER
		IceServerProcess server(make_pair(string("alice"), string("wonderland")));
		Peers peers;
		peers.config1.iceServers.push_back(server.turn("alice", "not-the-password"));
		peers.config1.iceTransportPolicy = TransportPolicy::Relay;
		peers.create();
		s.given("a peer restricted to relayed candidates with a wrong TURN password");
		s.when("it gathers candidates");
		auto dc = peers.pc1->createDataChannel("refused");
		waitFor([&] {
			return peers.pc1->gatheringState() == PeerConnection::GatheringState::Complete;
		}, 10s);
		s.then("no relayed candidate is gathered");
		bool relayed = false;
		for (auto c : peers.localCandidates(1)) {
			c.resolve();
			if (c.type() == Candidate::Type::Relayed)
				relayed = true;
		}
		s.expect(!relayed, "7.2", "an Allocate request that fails authentication is rejected");
#endif
	});
}

TestResult test_rfc8656_uri_transports() {
	return run("RFC 8656", "TURN URIs select the transport to the server", [](Story &s) {
		s.given("TURN URIs with and without a transport parameter (RFC 7065)");
		IceServer plain("turn:u:p@turn.example.com");
		IceServer udp("turn:u:p@turn.example.com:3479?transport=udp");
		IceServer tcp("turn:u:p@turn.example.com?transport=tcp");
		IceServer tls("turns:u:p@turn.example.com");
		s.then("each one uses the right transport and port");
		s.expect(plain.type == IceServer::Type::Turn && plain.relayType == IceServer::RelayType::TurnUdp &&
		             plain.port == 3478,
		         "3.1", "turn: defaults to UDP on port 3478");
		s.expect(udp.relayType == IceServer::RelayType::TurnUdp && udp.port == 3479, "3.1",
		         "transport=udp and an explicit port are honored");
		s.expect(tcp.relayType == IceServer::RelayType::TurnTcp && tcp.port == 3478, "3.1",
		         "transport=tcp selects TURN over TCP");
		s.expect(tls.relayType == IceServer::RelayType::TurnTls && tls.port == 5349, "3.1",
		         "turns: selects TURN over TLS on port 5349");
		s.expect(plain.username == "u" && plain.password == "p", "9.2",
		         "the long-term credentials are kept for authentication");
	});
}
