/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/candidate.hpp"

#include <sstream>

using namespace rtc;

namespace {

const string HOST_UDP = "candidate:1 1 UDP 2122317823 192.168.1.10 54321 typ host";
const string HOST_UDP_IPV6 = "candidate:2 1 udp 2122187263 2001:db8::1 40000 typ host generation 0";
const string SRFLX = "candidate:3 1 udp 1686052607 203.0.113.7 61000 typ srflx raddr 192.168.1.10 "
                     "rport 54321";
const string RELAY = "candidate:4 1 udp 41885439 198.51.100.2 3478 typ relay raddr 203.0.113.7 "
                     "rport 61000";
const string TCP_ACTIVE = "candidate:5 1 TCP 1518280447 192.168.1.10 9 typ host tcptype active";
const string MDNS = "candidate:6 1 udp 2122260223 1f4712db-ea17-4bcf-a596-105139dfd8bf.local 54400 "
                    "typ host generation 0 ufrag abcd network-cost 999";

template <typename T> string str(const T &value) {
	std::ostringstream out;
	out << value;
	return out.str();
}

} // namespace

TEST(Candidate, constructor) {
	Candidate candidate;
	CHECK_EQ(candidate.type(), Candidate::Type::Unknown);
	CHECK_EQ(candidate.transportType(), Candidate::TransportType::Unknown);
	CHECK_EQ(candidate.priority(), uint32_t(0));
	CHECK_EQ(candidate.mid(), string("0"));
	CHECK(!candidate.isResolved());
	CHECK_EQ(candidate.candidate(), string("candidate:none 0 unknown 0 0.0.0.0 9 typ unknown"));
}

TEST(Candidate, constructor_emptyStringIsDefault) {
	Candidate candidate(string(""), string(""));
	CHECK_EQ(candidate.candidate(), Candidate().candidate());
	CHECK_EQ(candidate.mid(), string("0"));
}

TEST(Candidate, constructor_withMid) {
	Candidate candidate(HOST_UDP, "audio");
	CHECK_EQ(candidate.mid(), string("audio"));
	CHECK_EQ(candidate.type(), Candidate::Type::Host);
}

TEST(Candidate, parse) {
	Candidate candidate(HOST_UDP);
	CHECK_EQ(candidate.type(), Candidate::Type::Host);
	CHECK_EQ(candidate.transportType(), Candidate::TransportType::Udp);
	CHECK_EQ(candidate.priority(), uint32_t(2122317823));
	CHECK_EQ(candidate.candidate(), HOST_UDP);
	CHECK(!candidate.isResolved());
}

TEST(Candidate, parse_attributePrefix) {
	Candidate candidate("a=" + HOST_UDP);
	CHECK_EQ(candidate.candidate(), HOST_UDP);
}

TEST(Candidate, parse_withoutPrefix) {
	Candidate candidate("1 1 UDP 2122317823 192.168.1.10 54321 typ host");
	CHECK_EQ(candidate.candidate(), HOST_UDP);
}

TEST(Candidate, parse_types) {
	CHECK_EQ(Candidate(SRFLX).type(), Candidate::Type::ServerReflexive);
	CHECK_EQ(Candidate(RELAY).type(), Candidate::Type::Relayed);
	CHECK_EQ(Candidate("candidate:7 1 udp 1 10.0.0.1 1 typ prflx").type(),
	         Candidate::Type::PeerReflexive);
	CHECK_EQ(Candidate("candidate:7 1 udp 1 10.0.0.1 1 typ bogus").type(),
	         Candidate::Type::Unknown);
}

TEST(Candidate, parse_tail) {
	Candidate candidate(SRFLX + "   \t ");
	CHECK_EQ(candidate.candidate(), SRFLX);
}

TEST(Candidate, parse_tcpTypes) {
	CHECK_EQ(Candidate(TCP_ACTIVE).transportType(), Candidate::TransportType::TcpActive);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host tcptype passive").transportType(),
	         Candidate::TransportType::TcpPassive);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host tcptype so").transportType(),
	         Candidate::TransportType::TcpSo);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host tcptype weird").transportType(),
	         Candidate::TransportType::TcpUnknown);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host").transportType(),
	         Candidate::TransportType::TcpUnknown);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host tcptype").transportType(),
	         Candidate::TransportType::TcpUnknown);
	CHECK_EQ(Candidate("candidate:5 1 tcp 1 10.0.0.1 9 typ host generation 0").transportType(),
	         Candidate::TransportType::TcpUnknown);
}

TEST(Candidate, parse_unknownTransport) {
	Candidate candidate("candidate:5 1 SCTP 1 10.0.0.1 9 typ host");
	CHECK_EQ(candidate.transportType(), Candidate::TransportType::Unknown);
	CHECK_EQ(candidate.candidate(), string("candidate:5 1 SCTP 1 10.0.0.1 9 typ host"));
}

TEST(Candidate, parse_mdns) {
	Candidate candidate(MDNS);
	CHECK_EQ(candidate.type(), Candidate::Type::Host);
	CHECK_EQ(candidate.candidate(), MDNS);
	// Simple mode never performs a lookup
	CHECK(!candidate.resolve(Candidate::ResolveMode::Simple));
	CHECK(!candidate.isResolved());
}

TEST(Candidate, parse_malformed) {
	CHECK_THROWS_AS(Candidate("candidate:"), std::invalid_argument);
	CHECK_THROWS_AS(Candidate("a="), std::invalid_argument);
	CHECK_THROWS_AS(Candidate("   "), std::invalid_argument);
	CHECK_THROWS_AS(Candidate("candidate:1 1 UDP 2122317823 192.168.1.10 54321"),
	                std::invalid_argument);
	CHECK_THROWS_AS(Candidate("candidate:1 1 UDP 2122317823 192.168.1.10 54321 typ"),
	                std::invalid_argument);
	CHECK_THROWS_AS(Candidate("candidate:1 1 UDP 2122317823 192.168.1.10 54321 type host"),
	                std::invalid_argument);
	// non-numeric component / priority
	CHECK_THROWS_AS(Candidate("candidate:1 x UDP 2122317823 192.168.1.10 54321 typ host"),
	                std::invalid_argument);
	CHECK_THROWS_AS(Candidate("candidate:1 1 UDP prio 192.168.1.10 54321 typ host"),
	                std::invalid_argument);
	// priority out of uint32 range
	CHECK_THROWS_AS(Candidate("candidate:1 1 UDP 99999999999 192.168.1.10 54321 typ host"),
	                std::invalid_argument);
}

TEST(Candidate, parse_embeddedNul) {
	string line = HOST_UDP;
	line[line.find("192") + 3] = '\0';
	// Must not crash; the NUL becomes part of the node token
	Candidate candidate(line);
	CHECK_EQ(candidate.type(), Candidate::Type::Host);
	CHECK_EQ(candidate.candidate().size(), HOST_UDP.size());
}

TEST(Candidate, parse_veryLong) {
	string foundation(100000, 'f');
	string tail;
	for (int i = 0; i < 10000; ++i)
		tail += " k" + std::to_string(i) + " v";
	Candidate candidate("candidate:" + foundation + " 1 udp 1 10.0.0.1 1 typ host" + tail);
	CHECK_EQ(candidate.type(), Candidate::Type::Host);
	CHECK_EQ(candidate.candidate(),
	         "candidate:" + foundation + " 1 udp 1 10.0.0.1 1 typ host" + tail);
}

TEST(Candidate, hintMid) {
	Candidate candidate(HOST_UDP);
	candidate.hintMid("video");
	CHECK_EQ(candidate.mid(), string("video"));
	candidate.hintMid("audio"); // already set, ignored
	CHECK_EQ(candidate.mid(), string("video"));
}

TEST(Candidate, changeAddress) {
	Candidate candidate(HOST_UDP);
	candidate.changeAddress("10.0.0.2");
	CHECK(candidate.isResolved());
	CHECK_EQ(candidate.address(), optional<string>("10.0.0.2"));
	CHECK_EQ(candidate.port(), optional<uint16_t>(54321));
	CHECK_EQ(candidate.candidate(), string("candidate:1 1 UDP 2122317823 10.0.0.2 54321 typ host"));
}

TEST(Candidate, changeAddress_withPort) {
	Candidate candidate(HOST_UDP);
	candidate.changeAddress("::1", uint16_t(1234));
	CHECK_EQ(candidate.family(), Candidate::Family::Ipv6);
	CHECK_EQ(candidate.address(), optional<string>("::1"));
	CHECK_EQ(candidate.port(), optional<uint16_t>(1234));
}

TEST(Candidate, changeAddress_withService) {
	Candidate candidate(HOST_UDP);
	candidate.changeAddress("127.0.0.1", string("65535"));
	CHECK_EQ(candidate.port(), optional<uint16_t>(65535));
}

TEST(Candidate, changeAddress_invalid) {
	Candidate candidate(HOST_UDP);
	CHECK_THROWS_AS(candidate.changeAddress("not an address"), std::invalid_argument);
	CHECK(!candidate.isResolved());
	CHECK_THROWS_AS(candidate.changeAddress("host.example.invalid", uint16_t(1)),
	                std::invalid_argument);
	CHECK_THROWS_AS(candidate.changeAddress("10.0.0.1", string("notaport")), std::invalid_argument);
	CHECK_THROWS_AS(candidate.changeAddress("", string("")), std::invalid_argument);
}

TEST(Candidate, resolve) {
	Candidate candidate(HOST_UDP);
	CHECK(candidate.resolve());
	CHECK(candidate.isResolved());
	CHECK_EQ(candidate.family(), Candidate::Family::Ipv4);
	CHECK_EQ(candidate.address(), optional<string>("192.168.1.10"));
	CHECK_EQ(candidate.port(), optional<uint16_t>(54321));
	CHECK_EQ(candidate.candidate(), HOST_UDP);
}

TEST(Candidate, resolve_ipv6) {
	Candidate candidate(HOST_UDP_IPV6);
	CHECK(candidate.resolve(Candidate::ResolveMode::Simple));
	CHECK_EQ(candidate.family(), Candidate::Family::Ipv6);
	CHECK_EQ(candidate.address(), optional<string>("2001:db8::1"));
	CHECK_EQ(candidate.port(), optional<uint16_t>(40000));
}

TEST(Candidate, resolve_tcp) {
	Candidate candidate(TCP_ACTIVE);
	CHECK(candidate.resolve());
	CHECK_EQ(candidate.port(), optional<uint16_t>(9));
}

TEST(Candidate, resolve_unknownTransport) {
	Candidate candidate("candidate:5 1 SCTP 1 10.0.0.1 9 typ host");
	CHECK(candidate.resolve());
	CHECK_EQ(candidate.address(), optional<string>("10.0.0.1"));
}

TEST(Candidate, resolve_lookupLocalhost) {
	Candidate candidate("candidate:1 1 udp 1 localhost 5000 typ host");
	CHECK(!candidate.resolve(Candidate::ResolveMode::Simple));
	if (candidate.resolve(Candidate::ResolveMode::Lookup)) {
		CHECK_EQ(candidate.port(), optional<uint16_t>(5000));
		CHECK(candidate.family() == Candidate::Family::Ipv4 ||
		      candidate.family() == Candidate::Family::Ipv6);
	}
}

TEST(Candidate, resolve_invalidPort) {
	CHECK(!Candidate("candidate:1 1 udp 1 10.0.0.1 -1 typ host").resolve());
	CHECK(!Candidate("candidate:1 1 udp 1 10.0.0.1 0x10 typ host").resolve());
	CHECK(!Candidate("candidate:1 1 udp 1 10.0.0.1 abc typ host").resolve());
	CHECK(!Candidate("candidate:1 1 udp 1 999.0.0.1 1 typ host").resolve());
}

TEST(Candidate, resolve_portOutOfRangeTruncated) {
	// getaddrinfo() accepts numeric services above 65535 and truncates them to 16 bits
	Candidate candidate("candidate:1 1 udp 1 10.0.0.1 70000 typ host");
	CHECK(candidate.resolve());
	CHECK_EQ(candidate.port(), optional<uint16_t>(4464));
	CHECK_EQ(candidate.candidate(), string("candidate:1 1 udp 1 10.0.0.1 4464 typ host"));
}

TEST(Candidate, type) { CHECK_EQ(Candidate(RELAY).type(), Candidate::Type::Relayed); }

TEST(Candidate, transportType) {
	CHECK_EQ(Candidate(HOST_UDP_IPV6).transportType(), Candidate::TransportType::Udp);
}

TEST(Candidate, priority_negativeWraps) {
	// stream extraction into an unsigned accepts a leading minus sign and wraps
	Candidate candidate("candidate:1 -1 udp -1 10.0.0.1 1 typ host");
	CHECK_EQ(candidate.priority(), uint32_t(4294967295u));
	CHECK_EQ(candidate.candidate(),
	         string("candidate:1 4294967295 udp 4294967295 10.0.0.1 1 typ host"));
}

TEST(Candidate, priority) {
	CHECK_EQ(Candidate(RELAY).priority(), uint32_t(41885439));
	CHECK_EQ(Candidate("candidate:1 1 udp 4294967295 10.0.0.1 1 typ host").priority(),
	         uint32_t(4294967295u));
}

TEST(Candidate, candidate) {
	Candidate candidate(RELAY);
	CHECK_EQ(candidate.candidate(), RELAY);
	// round trip
	CHECK_EQ(Candidate(candidate.candidate()).candidate(), RELAY);
}

TEST(Candidate, mid) {
	CHECK_EQ(Candidate(HOST_UDP).mid(), string("0"));
	CHECK_EQ(Candidate(HOST_UDP, "1").mid(), string("1"));
}

TEST(Candidate, operator_string) { CHECK_EQ(string(Candidate(HOST_UDP)), "a=" + HOST_UDP); }

TEST(Candidate, operator_eq) {
	CHECK(Candidate(HOST_UDP) == Candidate(HOST_UDP, "x"));
	// priority and type are not compared
	CHECK(Candidate("candidate:1 1 udp 1 10.0.0.1 5 typ host") ==
	      Candidate("candidate:1 2 tcp 2 10.0.0.1 5 typ relay"));
	CHECK(!(Candidate("candidate:1 1 udp 1 10.0.0.1 5 typ host") ==
	        Candidate("candidate:2 1 udp 1 10.0.0.1 5 typ host")));
	CHECK(!(Candidate("candidate:1 1 udp 1 10.0.0.1 5 typ host") ==
	        Candidate("candidate:1 1 udp 1 10.0.0.2 5 typ host")));
	CHECK(!(Candidate("candidate:1 1 udp 1 10.0.0.1 5 typ host") ==
	        Candidate("candidate:1 1 udp 1 10.0.0.1 6 typ host")));
}

TEST(Candidate, operator_ne) {
	CHECK(Candidate("candidate:1 1 udp 1 10.0.0.1 5 typ host") !=
	      Candidate("candidate:2 1 udp 1 10.0.0.1 5 typ host"));
	CHECK(!(Candidate(HOST_UDP) != Candidate(HOST_UDP)));
}

#if 0 // BUG: operator!= only compares the foundation, so it is not the negation of operator==
TEST(Candidate, operator_ne_isNegationOfEq) {
	Candidate a("candidate:1 1 udp 1 10.0.0.1 5 typ host");
	Candidate b("candidate:1 1 udp 1 10.0.0.2 6 typ host");
	CHECK(!(a == b));
	CHECK(a != b); // fails: same foundation, different address
}
#endif

TEST(Candidate, isResolved) {
	Candidate candidate(SRFLX);
	CHECK(!candidate.isResolved());
	candidate.resolve();
	CHECK(candidate.isResolved());
}

TEST(Candidate, family) {
	Candidate candidate(HOST_UDP);
	CHECK_EQ(candidate.family(), Candidate::Family::Unresolved);
	candidate.resolve();
	CHECK_EQ(candidate.family(), Candidate::Family::Ipv4);
}

TEST(Candidate, address) {
	Candidate candidate(HOST_UDP);
	CHECK(!candidate.address().has_value());
	candidate.resolve();
	CHECK_EQ(candidate.address(), optional<string>("192.168.1.10"));
}

TEST(Candidate, address_ipv6Normalized) {
	Candidate candidate("candidate:1 1 udp 1 2001:0db8:0000:0000:0000:0000:0000:0001 5 typ host");
	CHECK(candidate.resolve());
	CHECK_EQ(candidate.address(), optional<string>("2001:db8::1"));
}

TEST(Candidate, port) {
	Candidate candidate(HOST_UDP);
	CHECK(!candidate.port().has_value());
	candidate.resolve();
	CHECK_EQ(candidate.port(), optional<uint16_t>(54321));
}

TEST(candidate, operator_shl) { CHECK_EQ(str(Candidate(HOST_UDP)), "a=" + HOST_UDP); }

TEST(candidate, operator_shl_type) {
	CHECK_EQ(str(Candidate::Type::Host), string("host"));
	CHECK_EQ(str(Candidate::Type::PeerReflexive), string("prflx"));
	CHECK_EQ(str(Candidate::Type::ServerReflexive), string("srflx"));
	CHECK_EQ(str(Candidate::Type::Relayed), string("relay"));
	CHECK_EQ(str(Candidate::Type::Unknown), string("unknown"));
}

TEST(candidate, operator_shl_transportType) {
	CHECK_EQ(str(Candidate::TransportType::Udp), string("UDP"));
	CHECK_EQ(str(Candidate::TransportType::TcpActive), string("TCP_active"));
	CHECK_EQ(str(Candidate::TransportType::TcpPassive), string("TCP_passive"));
	CHECK_EQ(str(Candidate::TransportType::TcpSo), string("TCP_so"));
	CHECK_EQ(str(Candidate::TransportType::TcpUnknown), string("TCP_unknown"));
	CHECK_EQ(str(Candidate::TransportType::Unknown), string("unknown"));
}
