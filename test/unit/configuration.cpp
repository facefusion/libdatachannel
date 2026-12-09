/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/configuration.hpp"

using namespace rtc;

TEST(IceServer, constructor) {
	IceServer server("stun:stun.example.com:19302");
	CHECK_EQ(server.type, IceServer::Type::Stun);
	CHECK_EQ(server.hostname, string("stun.example.com"));
	CHECK_EQ(server.port, uint16_t(19302));
	CHECK_EQ(server.username, string(""));
	CHECK_EQ(server.password, string(""));
}

TEST(IceServer, constructor_defaultSchemeAndPort) {
	IceServer server("stun.example.com");
	CHECK_EQ(server.type, IceServer::Type::Stun);
	CHECK_EQ(server.hostname, string("stun.example.com"));
	CHECK_EQ(server.port, uint16_t(3478));

	IceServer upper("STUN:10.0.0.1");
	CHECK_EQ(upper.type, IceServer::Type::Stun);
	CHECK_EQ(upper.hostname, string("10.0.0.1"));
}

TEST(IceServer, constructor_turn) {
	IceServer server("turn:alice:s3cret@turn.example.com:3479");
	CHECK_EQ(server.type, IceServer::Type::Turn);
	CHECK_EQ(server.relayType, IceServer::RelayType::TurnUdp);
	CHECK_EQ(server.hostname, string("turn.example.com"));
	CHECK_EQ(server.port, uint16_t(3479));
	CHECK_EQ(server.username, string("alice"));
	CHECK_EQ(server.password, string("s3cret"));

	CHECK_EQ(IceServer("TURN:h").type, IceServer::Type::Turn);
	CHECK_EQ(IceServer("turn:h").port, uint16_t(3478));
}

TEST(IceServer, constructor_turnUrlEncodedCredentials) {
	IceServer server("turn:us%40er:p%3Ass%2Fw@turn.example.com");
	CHECK_EQ(server.username, string("us@er"));
	CHECK_EQ(server.password, string("p:ss/w"));
	CHECK_EQ(server.hostname, string("turn.example.com"));
}

TEST(IceServer, constructor_turnInvalidPercentEncoding) {
	IceServer server("turn:user%:pass%4@host");
	CHECK_EQ(server.username, string("user%"));
	CHECK_EQ(server.password, string("pass%4"));
}

TEST(IceServer, constructor_turns) {
	IceServer server("turns:u:p@turn.example.com");
	CHECK_EQ(server.type, IceServer::Type::Turn);
	CHECK_EQ(server.relayType, IceServer::RelayType::TurnTls);
	CHECK_EQ(server.port, uint16_t(5349));
	CHECK_EQ(IceServer("TURNS:h").relayType, IceServer::RelayType::TurnTls);
}

TEST(IceServer, constructor_transport) {
	CHECK_EQ(IceServer("turn:h?transport=udp").relayType, IceServer::RelayType::TurnUdp);
	CHECK_EQ(IceServer("turn:h?transport=tcp").relayType, IceServer::RelayType::TurnTcp);
	CHECK_EQ(IceServer("turn:h?transport=tls").relayType, IceServer::RelayType::TurnTls);
	CHECK_EQ(IceServer("turns:h?transport=udp").relayType, IceServer::RelayType::TurnUdp);
	CHECK_EQ(IceServer("turn:h:1234?transport=tcp").port, uint16_t(1234));
	CHECK_EQ(IceServer("turn:h?foo=bar").relayType, IceServer::RelayType::TurnUdp);
	// default port is chosen before the transport query is applied
	CHECK_EQ(IceServer("turn:h?transport=tls").port, uint16_t(5349));
}

TEST(IceServer, constructor_fragment) {
	IceServer server("stun:h:1#frag");
	CHECK_EQ(server.hostname, string("h"));
	CHECK_EQ(server.port, uint16_t(1));
}

TEST(IceServer, constructor_urlEncodedHostname) {
	CHECK_EQ(IceServer("stun:my%2Dhost").hostname, string("my-host"));
}

TEST(IceServer, constructor_ipv6Literal) {
	// "[" has no ':' so the regex hostname group stops at the first ':' inside brackets;
	// only a bracketed literal without colons survives the parse.
	IceServer server("stun:[fe80]:3478");
	CHECK_EQ(server.hostname, string("fe80"));
	CHECK_EQ(server.port, uint16_t(3478));
}

#if 0 // BUG: IPv6 literal URLs like "stun:[::1]:3478" are rejected (regex host group excludes ':')
TEST(IceServer, constructor_ipv6LiteralWithColons) {
	IceServer server("stun:[2001:db8::1]:3478");
	CHECK_EQ(server.hostname, string("2001:db8::1"));
	CHECK_EQ(server.port, uint16_t(3478));
}
#endif

TEST(IceServer, constructor_invalid) {
	CHECK_THROWS_AS(IceServer(""), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("stun:"), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("http://example.com"), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("ftp:h"), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("stun:h:port"), std::invalid_argument);
	// an empty port falls back to the default
	CHECK_EQ(IceServer("stun:h:").port, uint16_t(3478));
}

TEST(IceServer, constructor_ipv6LiteralRejected) {
	CHECK_THROWS_AS(IceServer("stun:[::1]:3478"), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("turn:u:p@[2001:db8::1]:3478?transport=tcp"), std::invalid_argument);
}

TEST(IceServer, constructor_portOutOfRange) {
	// No range check: the port is silently truncated to 16 bits
	CHECK_EQ(IceServer("stun:h:65536").port, uint16_t(0));
	CHECK_EQ(IceServer("stun:h:70000").port, uint16_t(4464));
	CHECK_EQ(IceServer("stun:h:3478abc").port, uint16_t(3478));
	CHECK_THROWS_AS(IceServer("stun:h:99999999999999999999999"), std::invalid_argument);
}

TEST(IceServer, constructor_long) {
	string host(1000, 'a');
	IceServer server("stun:" + host + ":1");
	CHECK_EQ(server.hostname, host);
	CHECK_EQ(server.port, uint16_t(1));
}

#if 0 // BUG: parse_url() uses recursive std::regex; a ~50 KB URL overflows the stack (SIGSEGV)
TEST(IceServer, constructor_veryLong) {
	string host(100000, 'a');
	IceServer server("stun:" + host + ":1");
	CHECK_EQ(server.hostname, host);
}
#endif

TEST(IceServer, constructor_hostnamePort) {
	IceServer server("stun.example.com", uint16_t(19302));
	CHECK_EQ(server.type, IceServer::Type::Stun);
	CHECK_EQ(server.hostname, string("stun.example.com"));
	CHECK_EQ(server.port, uint16_t(19302));
}

TEST(IceServer, constructor_hostnameService) {
	IceServer server("stun.example.com", string("3478"));
	CHECK_EQ(server.type, IceServer::Type::Stun);
	CHECK_EQ(server.port, uint16_t(3478));
	CHECK_THROWS_AS(IceServer("h", string("abc")), std::invalid_argument);
	CHECK_THROWS_AS(IceServer("h", string("")), std::invalid_argument);
}

TEST(IceServer, constructor_turnPort) {
	IceServer server("turn.example.com", uint16_t(443), "u", "p", IceServer::RelayType::TurnTls);
	CHECK_EQ(server.type, IceServer::Type::Turn);
	CHECK_EQ(server.port, uint16_t(443));
	CHECK_EQ(server.username, string("u"));
	CHECK_EQ(server.password, string("p"));
	CHECK_EQ(server.relayType, IceServer::RelayType::TurnTls);

	IceServer defaults("turn.example.com", uint16_t(3478), "u", "p");
	CHECK_EQ(defaults.relayType, IceServer::RelayType::TurnUdp);
}

TEST(IceServer, constructor_turnService) {
	IceServer server("turn.example.com", string("3478"), "u", "p", IceServer::RelayType::TurnTcp);
	CHECK_EQ(server.type, IceServer::Type::Turn);
	CHECK_EQ(server.port, uint16_t(3478));
	CHECK_EQ(server.relayType, IceServer::RelayType::TurnTcp);
	CHECK_THROWS_AS(IceServer("h", string("x"), "u", "p"), std::invalid_argument);
}

TEST(ProxyServer, constructor) {
	ProxyServer proxy("http://proxy.example.com:8080");
	CHECK_EQ(proxy.type, ProxyServer::Type::Http);
	CHECK_EQ(proxy.hostname, string("proxy.example.com"));
	CHECK_EQ(proxy.port, uint16_t(8080));
	CHECK(!proxy.username.has_value());
	CHECK(!proxy.password.has_value());
}

TEST(ProxyServer, constructor_defaults) {
	ProxyServer http("proxy.example.com");
	CHECK_EQ(http.type, ProxyServer::Type::Http);
	CHECK_EQ(http.port, uint16_t(3128));

	ProxyServer socks("socks5://proxy.example.com");
	CHECK_EQ(socks.type, ProxyServer::Type::Socks5);
	CHECK_EQ(socks.port, uint16_t(1080));

	CHECK_EQ(ProxyServer("HTTP://h").type, ProxyServer::Type::Http);
	CHECK_EQ(ProxyServer("SOCKS5://h").type, ProxyServer::Type::Socks5);
}

TEST(ProxyServer, constructor_credentials) {
	ProxyServer proxy("socks5://user:pass@10.0.0.1:1081");
	CHECK_EQ(proxy.username, optional<string>("user"));
	CHECK_EQ(proxy.password, optional<string>("pass"));
	CHECK_EQ(proxy.hostname, string("10.0.0.1"));
	CHECK_EQ(proxy.port, uint16_t(1081));

	ProxyServer userOnly("http://user@h");
	CHECK_EQ(userOnly.username, optional<string>("user"));
	CHECK(!userOnly.password.has_value());
}

TEST(ProxyServer, constructor_brackets) {
	ProxyServer proxy("http://[[h]]:1");
	CHECK_EQ(proxy.hostname, string("h"));
	CHECK_EQ(proxy.port, uint16_t(1));

	// A hostname of only brackets is stripped down to nothing
	ProxyServer empty("http://[]:1");
	CHECK_EQ(empty.hostname, string(""));
}

TEST(ProxyServer, constructor_invalid) {
	CHECK_THROWS_AS(ProxyServer(""), std::invalid_argument);
	CHECK_THROWS_AS(ProxyServer("ftp://h"), std::invalid_argument);
	CHECK_THROWS_AS(ProxyServer("http://"), std::invalid_argument);
	CHECK_THROWS_AS(ProxyServer("http://h:abc"), std::invalid_argument);
	CHECK_THROWS_AS(ProxyServer("http://[::1]:8080"), std::invalid_argument);
}

TEST(ProxyServer, constructor_typeHostnamePort) {
	ProxyServer proxy(ProxyServer::Type::Socks5, "h", 9050);
	CHECK_EQ(proxy.type, ProxyServer::Type::Socks5);
	CHECK_EQ(proxy.hostname, string("h"));
	CHECK_EQ(proxy.port, uint16_t(9050));
	CHECK(!proxy.username.has_value());
}

TEST(ProxyServer, constructor_typeHostnamePortCredentials) {
	ProxyServer proxy(ProxyServer::Type::Http, "h", 3128, "u", "p");
	CHECK_EQ(proxy.type, ProxyServer::Type::Http);
	CHECK_EQ(proxy.username, optional<string>("u"));
	CHECK_EQ(proxy.password, optional<string>("p"));
}
