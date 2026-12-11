/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8445: Interactive Connectivity Establishment (ICE)

#include "helpers/iceserver.hpp"
#include "helpers/peers.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#include <map>
#include <set>

using namespace rtc;
using namespace std;
using namespace story;

namespace {

string iceChars() {
	return "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
}

bool onlyIceChars(const string &s) { return s.find_first_not_of(iceChars()) == string::npos; }

} // namespace

TestResult test_rfc8445_candidate_priorities() {
	return run("RFC 8445", "Candidate priorities follow the type and component rules", [](Story &s) {
		requireIceServer();
#if RTC_STORY_JUICE_SERVER
		IceServerProcess server(make_pair(string("user"), string("secret")));
		Peers peers;
		peers.config1.iceServers.push_back(server.stun());
		peers.config1.iceServers.push_back(server.turn("user", "secret"));
		peers.create();
		s.given("a peer with a STUN and a TURN server");
		s.when("it gathers candidates");
		auto dc = peers.pc1->createDataChannel("priorities");
		waitFor([&] {
			return peers.pc1->gatheringState() == PeerConnection::GatheringState::Complete;
		});
		auto candidates = peers.localCandidates(1);
		map<Candidate::Type, set<uint32_t>> typePreferences;
		bool componentOk = true;
		for (auto c : candidates) {
			c.resolve();
			typePreferences[c.type()].insert(c.priority() >> 24);
			if ((c.priority() & 0xFF) != 256 - 1)
				componentOk = false;
		}
		s.then("host, server reflexive and relayed candidates are gathered");
		s.expect(typePreferences.count(Candidate::Type::Host) &&
		             typePreferences.count(Candidate::Type::ServerReflexive) &&
		             typePreferences.count(Candidate::Type::Relayed),
		         "5.1.1", "the agent gathers every candidate type");
		s.and_("the priority encodes the type preference and the component ID");
		s.expect(componentOk, "5.1.2.1", "the low byte of the priority is 256 minus the component ID 1");
		bool identical = true;
		for (const auto &[type, prefs] : typePreferences)
			if (prefs.size() != 1)
				identical = false;
		s.expect(identical, "5.1.2.2", "candidates of the same type have the same type preference");
		set<uint32_t> distinct;
		for (const auto &[type, prefs] : typePreferences)
			distinct.insert(*prefs.begin());
		s.expect(distinct.size() == typePreferences.size(), "5.1.2.2",
		         "candidates of different types have different type preferences");
		uint32_t host = *typePreferences[Candidate::Type::Host].begin();
		uint32_t srflx = *typePreferences[Candidate::Type::ServerReflexive].begin();
		uint32_t relay = *typePreferences[Candidate::Type::Relayed].begin();
		s.expect(host > srflx && srflx > relay, "5.1.2.2",
		         "host is preferred over server reflexive, which is preferred over relayed");
#endif
	});
}

TestResult test_rfc8445_credentials() {
	return run("RFC 8445", "Each peer signals fresh ICE credentials of sufficient length", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two peers negotiating a session");
		auto dc = peers.pc1->createDataChannel("credentials");
		s.expect(peers.waitConnected(), "5.3", "the peers connect");
		s.then("ufrag and password have the minimum length and only ice-chars");
		Description offer(peers.descriptions(1).front());
		Description answer(peers.descriptions(2).front());
		for (auto *d : {&offer, &answer}) {
			auto ufrag = d->iceUfrag().value_or("");
			auto pwd = d->icePwd().value_or("");
			s.expect(ufrag.size() >= 4 && onlyIceChars(ufrag), "5.3",
			         "the username fragment has at least 4 ice-chars");
			s.expect(pwd.size() >= 22 && onlyIceChars(pwd), "5.3",
			         "the password has at least 22 ice-chars");
		}
		s.expect(offer.iceUfrag() != answer.iceUfrag() && offer.icePwd() != answer.icePwd(), "5.3",
		         "each agent has its own credentials");
	});
}

TestResult test_rfc8445_wrong_password() {
	return run("RFC 8445", "Checks signed with the wrong password do not establish a connection", [](Story &s) {
		Peers peers;
		peers.mangleAnswer = [](Description &d) {
			d.setIceAttribute(d.iceUfrag().value_or("abcd"), "wrongpasswordwrongpassword");
		};
		peers.create();
		s.given("an answer whose ICE password was replaced in signaling");
		s.when("the peers run connectivity checks");
		auto dc = peers.pc1->createDataChannel("wrong");
		bool connected = peers.waitConnected(6s);
		s.then("the checks fail message integrity and the peers never connect");
		s.expect(!connected, "7.2.2",
		         "a check is only valid if it is authenticated with the peer's password");
	});
}

TestResult test_rfc8445_selected_pair() {
	return run("RFC 8445", "Both agents agree on the nominated candidate pair", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two peers on the same host");
		auto dc = peers.pc1->createDataChannel("pair");
		s.expect(peers.waitConnected(), "8", "the peers connect");
		s.then("ICE is connected or completed on both sides");
		auto connectedState = [](PeerConnection::IceState st) {
			return st == PeerConnection::IceState::Connected ||
			       st == PeerConnection::IceState::Completed;
		};
		s.expect(connectedState(peers.pc1->iceState()) && connectedState(peers.pc2->iceState()), "8",
		         "both ICE agents conclude");
		s.and_("the selected pairs mirror each other");
		Candidate l1, r1, l2, r2;
		s.expect(peers.pc1->getSelectedCandidatePair(&l1, &r1) &&
		             peers.pc2->getSelectedCandidatePair(&l2, &r2),
		         "8.1.1", "both agents have a selected pair");
		l1.resolve();
		r1.resolve();
		l2.resolve();
		r2.resolve();
		s.expect(l1.port() == r2.port() && r1.port() == l2.port(), "8.1.1",
		         "the local candidate of one agent is the remote candidate of the other");
	});
}

TestResult test_rfc8445_roles_on_the_wire() {
	return run("RFC 8445", "Connectivity checks carry the ICE role, priority and credentials", [](Story &s) {
		requireSockets();
#if STORY_HAVE_SOCKETS
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		s.given("two peers connected through a tap");
		auto dc = peers.pc1->createDataChannel("roles");
		s.expect(peers.waitConnected(), "7.2", "the peers connect");
		Description offer(peers.descriptions(1).front());
		Description answer(peers.descriptions(2).front());
		string ufrag1 = offer.iceUfrag().value_or(""), ufrag2 = answer.iceUfrag().value_or("");

		s.then("the offerer is controlling and the answerer is controlled");
		bool controlling = true, controlled = true, priority = true, username = true;
		bool sawUseCandidate = false;
		size_t requests1 = 0, requests2 = 0;
		for (const auto &d : tap.datagrams(Kind::Stun)) {
			auto m = parseStun(d.data);
			if (m.method() != 1 || m.cls() != 0)
				continue;
			bool fromOfferer = d.from == 1;
			(fromOfferer ? requests1 : requests2)++;
			if (fromOfferer && (!m.attribute(0x802A) || m.attribute(0x8029)))
				controlling = false;
			if (!fromOfferer && (!m.attribute(0x8029) || m.attribute(0x802A)))
				controlled = false;
			if (!m.attribute(0x0024))
				priority = false;
			auto *user = m.attribute(0x0006);
			string expected = fromOfferer ? ufrag2 + ":" + ufrag1 : ufrag1 + ":" + ufrag2;
			if (!user || string(user->begin(), user->end()) != expected)
				username = false;
			if (m.attribute(0x0025)) {
				sawUseCandidate = true;
				if (!fromOfferer)
					controlled = false; // only the controlling agent nominates
			}
		}
		s.expect(requests1 > 0 && requests2 > 0, "7.2", "both agents send connectivity checks");
		s.expect(controlling, "7.1.3", "the offerer's checks carry ICE-CONTROLLING");
		s.expect(controlled, "7.1.3", "the answerer's checks carry ICE-CONTROLLED and never nominate");
		s.expect(priority, "7.1.1", "every check carries PRIORITY");
		s.expect(username, "7.2.2",
		         "USERNAME is the remote ufrag, a colon, then the local ufrag");
		s.expect(sawUseCandidate, "8.1.1", "the controlling agent nominates a pair with USE-CANDIDATE");
#endif
	});
}
