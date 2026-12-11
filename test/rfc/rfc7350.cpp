/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 7350: Datagram Transport Layer Security (DTLS) as Transport for
// Session Traversal Utilities for NAT (STUN)

#include "helpers/harness.hpp"

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc7350_turns_udp_is_not_cleartext() {
	return run("RFC 7350", "A turns: server over UDP is never used in the clear", [](Story &s) {
		knownGap(s, "turns: with transport=udp is parsed as plain TURN over UDP, so a server configured as secure is used in the clear; TURN over DTLS is not implemented (src/configuration.cpp)");
		s.given("a TURN server URI with the secure scheme and the UDP transport");
		const string url = "turns:user:pass@turn.example.com?transport=udp";
		s.when("the application configures it");
		optional<IceServer> server;
		string error;
		try {
			server.emplace(url);
		} catch (const exception &e) {
			error = e.what();
		}
		s.then("the library uses DTLS, or refuses the server, but never falls back to plain UDP");
		bool cleartext = server && server->type == IceServer::Type::Turn &&
		                 server->relayType == IceServer::RelayType::TurnUdp;
		s.expect(!cleartext, "4",
		         "\"turns\" with \"transport=udp\" means TURN over DTLS, not cleartext UDP");
	});
}

TestResult test_rfc7350_turns_tcp_is_tls() {
	return run("RFC 7350", "A turns: server over TCP uses TLS", [](Story &s) {
		knownGap(s, "turns: with transport=tcp is parsed as cleartext TURN over TCP instead of TLS (src/configuration.cpp)");
		s.given("a TURN server URI with the secure scheme and the TCP transport");
		IceServer server("turns:user:pass@turn.example.com?transport=tcp");
		s.then("the connection to the server is TLS over TCP, not cleartext TCP");
		s.expect(server.relayType == IceServer::RelayType::TurnTls, "4",
		         "\"turns\" always means a secured transport to the TURN server");
	});
}

TestResult test_rfc7350_default_ports() {
	return run("RFC 7350", "The secure TURN scheme defaults to port 5349", [](Story &s) {
		s.given("a turns: URI without a port");
		IceServer secure("turns:user:pass@turn.example.com");
		s.then("port 5349 is used, as registered for TURN over TLS and DTLS");
		s.expect(secure.port == 5349, "3", "the default port for turns is 5349");
		s.given("a turn: URI without a port");
		IceServer plain("turn:user:pass@turn.example.com");
		s.then("port 3478 is used");
		s.expect(plain.port == 3478, "3", "the default port for turn is 3478");
	});
}
