/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8838: Trickle ICE

#include "helpers/peers.hpp"
#include "helpers/sdp.hpp"

using namespace rtc;
using namespace std;
using namespace story;

namespace {

size_t candidateLines(const string &sdp) {
	size_t n = 0;
	for (const auto &l : sdpLines(sdp))
		if (startsWith(l, "a=candidate:"))
			++n;
	return n;
}

} // namespace

TestResult test_rfc8838_trickle_support() {
	return run("RFC 8838", "Both peers announce Trickle ICE support", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two peers negotiating a session");
		auto dc = peers.pc1->createDataChannel("trickle");
		s.expect(peers.waitConnected(), "3", "the peers connect");
		s.then("the offer and the answer carry the trickle ICE option");
		for (int peer : {1, 2}) {
			Description d(peers.descriptions(peer).front());
			auto options = d.iceOptions();
			s.expect(find(options.begin(), options.end(), "trickle") != options.end(), "3",
			         string(peer == 1 ? "the offer" : "the answer") +
			             " signals support with ice-options:trickle");
		}
	});
}

TestResult test_rfc8838_trickled_candidates() {
	return run("RFC 8838", "Candidates trickled after the description connect the peers", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("a peer that sends its offer before gathering candidates");
		auto dc = peers.pc1->createDataChannel("trickle");
		s.expect(peers.waitConnected(), "4", "the peers connect");
		s.then("the initial offer carries no candidate, they all came separately");
		s.expect(candidateLines(peers.descriptions(1).front()) == 0, "4",
		         "the offer can be sent before any candidate is gathered");
		s.expect(!peers.localCandidates(1).empty(), "4", "candidates are trickled afterwards");
	});
}

TestResult test_rfc8838_end_of_candidates() {
	return run("RFC 8838", "The end of gathering is signaled", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("a peer gathering candidates");
		auto dc = peers.pc1->createDataChannel("eoc");
		s.when("gathering completes");
		s.expect(waitFor([&] {
			         return peers.pc1->gatheringState() == PeerConnection::GatheringState::Complete;
		         }),
		         "13", "gathering completes");
		s.then("the local description signals end-of-candidates");
		auto local = peers.pc1->localDescription();
		s.expect(local && local->ended(), "13", "the description is marked as ended");
		s.expect(local && string(*local).find("a=end-of-candidates") != string::npos, "13",
		         "the SDP carries a=end-of-candidates");
	});
}

TestResult test_rfc8838_half_trickle() {
	return run("RFC 8838", "A peer that does not trickle still connects (half trickle)", [](Story &s) {
		Peers peers;
		peers.trickle = false;
		peers.create();
		s.given("two peers that only exchange complete descriptions");
		auto dc = peers.pc1->createDataChannel("full");
		s.when("the descriptions with all candidates are exchanged");
		s.then("the peers connect without any trickled candidate");
		s.expect(peers.waitConnected(), "5", "candidates in the description are enough");
		s.expect(candidateLines(peers.descriptions(1).front()) > 0, "5",
		         "the complete offer carries the candidates");
	});
}

TestResult test_rfc8838_duplicate_candidates() {
	return run("RFC 8838", "Receiving the same candidate twice is harmless", [](Story &s) {
		Peers peers;
		peers.create();
		atomic<bool> failed = false;
		s.given("a signaling channel that delivers every candidate twice");
		peers.pc1->onLocalCandidate([&](Candidate c) {
			try {
				peers.pc2->addRemoteCandidate(c);
				peers.pc2->addRemoteCandidate(c);
			} catch (const exception &) {
				failed = true;
			}
		});
		auto dc = peers.pc1->createDataChannel("dup");
		s.then("the peers connect and no error is raised");
		s.expect(peers.waitConnected(), "11", "duplicate candidates are ignored");
		s.expect(!failed && peers.errors().empty(), "11", "no error is reported for the duplicates");
	});
}
