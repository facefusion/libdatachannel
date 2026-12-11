/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8829: JavaScript Session Establishment Protocol (JSEP)

#include "helpers/iceserver.hpp"
#include "helpers/peers.hpp"
#include "helpers/sdp.hpp"
#include "helpers/track.hpp"

using namespace rtc;
using namespace std;
using namespace story;

namespace {

using SS = PeerConnection::SignalingState;

vector<string> mids(const string &sdp) {
	vector<string> out;
	for (size_t i = 0; i < mediaCount(sdp); ++i)
		out.push_back(findAttribute(mediaSection(sdp, i), "mid").value_or(""));
	return out;
}

string originLine(const string &sdp) {
	for (const auto &l : sdpLines(sdp))
		if (startsWith(l, "o="))
			return l;
	return "";
}

// o=<username> <sess-id> <sess-version> IN IP4 <address>
vector<string> words(const string &line) {
	vector<string> out;
	istringstream in(line);
	string w;
	while (in >> w)
		out.push_back(w);
	return out;
}

#if RTC_ENABLE_MEDIA
Description::Audio audioTrack(const string &mid, Description::Direction dir) {
	Description::Audio audio(mid, dir);
	audio.addOpusCodec(111);
	audio.addSSRC(1111, "cname-audio");
	return audio;
}
#endif

} // namespace

TestResult test_rfc8829_signaling_states() {
	return run("RFC 8829", "Offer and answer move both peers through the signaling states", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two peers in the stable state");
		s.expect(peers.pc1->signalingState() == SS::Stable, "3.2", "a new peer is stable");
		s.when("peer 1 creates an offer and peer 2 answers it");
		auto dc = peers.pc1->createDataChannel("states");
		s.expect(peers.waitConnected(), "3.2", "the peers connect");
		s.then("the offerer went through have-local-offer and the answerer through have-remote-offer");
		auto states1 = peers.signalingStates(1);
		auto states2 = peers.signalingStates(2);
		s.expect(states1.size() >= 2 && states1[0] == SS::HaveLocalOffer && states1.back() == SS::Stable,
		         "3.2", "the offerer goes stable -> have-local-offer -> stable");
		s.expect(states2.size() >= 2 && states2[0] == SS::HaveRemoteOffer && states2.back() == SS::Stable,
		         "3.2", "the answerer goes stable -> have-remote-offer -> stable");
	});
}

TestResult test_rfc8829_rollback() {
	return run("RFC 8829", "A local offer can be rolled back", [](Story &s) {
		Configuration config;
		config.disableAutoNegotiation = true;
		PeerConnection pc(config);
		auto dc = pc.createDataChannel("rollback");
		s.given("a peer that has set a local offer");
		pc.setLocalDescription(Description::Type::Offer);
		s.expect(pc.signalingState() == SS::HaveLocalOffer, "4.1.10", "the peer is in have-local-offer");
		s.when("the application rolls the offer back");
		bool threw = false;
		try {
			pc.setLocalDescription(Description::Type::Rollback);
		} catch (const exception &) {
			threw = true;
		}
		s.then("the peer is back in the stable state");
		s.expect(!threw, "4.1.10.2", "a rollback is accepted in have-local-offer");
		s.expect(pc.signalingState() == SS::Stable, "4.1.10.2", "the peer returns to stable");
		pc.close();
	});
}

TestResult test_rfc8829_answer_without_offer() {
	return run("RFC 8829", "An answer is refused when no offer is pending", [](Story &s) {
		Peers peers;
		peers.create();
		auto dc = peers.pc1->createDataChannel("x");
		s.expect(peers.waitConnected(), "5.6", "a session is established");
		Description answer(peers.descriptions(2).front(), "answer");
		s.given("a fresh peer in the stable state");
		PeerConnection fresh;
		s.when("an answer is applied as the remote description");
		bool threw = false;
		try {
			fresh.setRemoteDescription(answer);
		} catch (const exception &) {
			threw = true;
		}
		s.then("it is rejected, because an answer is only valid in have-local-offer");
		s.expect(threw, "5.6", "an answer in the stable state is an error");
		s.expect(fresh.signalingState() == SS::Stable, "5.6", "the peer stays stable");
		fresh.close();
	});
}

TestResult test_rfc8829_initial_offer_lines() {
	return run("RFC 8829", "The initial offer has the mandatory session lines", [](Story &s) {
		Peers peers;
		peers.create();
		auto dc = peers.pc1->createDataChannel("lines");
		s.expect(peers.waitConnected(), "5.2.1", "a session is established");
		auto offer = peers.descriptions(1).front();
		auto session = sessionSection(offer);
		s.then("the session section has v=0, a numeric o= line, s=- and t=0 0");
		s.expect(!session.empty() && session[0] == "v=0", "5.2.1", "the first line is v=0");
		auto o = words(originLine(offer));
		s.expect(o.size() == 6 && o[1].find_first_not_of("0123456789") == string::npos &&
		             o[1].size() <= 19 && o[3] == "IN",
		         "5.2.1", "the o= line has a numeric session id of at most 63 bits");
		s.expect(find(session.begin(), session.end(), "s=-") != session.end(), "5.2.1",
		         "the session name is s=-");
		s.expect(find(session.begin(), session.end(), "t=0 0") != session.end(), "5.2.1",
		         "the timing line is t=0 0");
		s.expect(findAttribute(session, "ice-options").value_or("").find("trickle") != string::npos,
		         "5.2.1", "a=ice-options:trickle is at session level");
	});
}

TestResult test_rfc8829_relay_policy() {
	return run("RFC 8829", "Under the relay policy only relayed candidates are used", [](Story &s) {
		knownGap(s, "the relay policy only filters the candidates that are signaled; the ICE agent still gathers host and server reflexive candidates and sometimes selects a server reflexive local candidate, so traffic bypasses the relay (src/impl/peerconnection.cpp processLocalCandidate, src/impl/icetransport.cpp)");
		requireIceServer();
#if RTC_STORY_JUICE_SERVER
		IceServerProcess server(make_pair(string("alice"), string("wonderland")));
		Peers peers;
		for (auto *c : {&peers.config1, &peers.config2}) {
			c->iceServers.push_back(server.turn("alice", "wonderland"));
			c->iceTransportPolicy = TransportPolicy::Relay;
		}
		peers.create();
		s.given("two peers with a TURN server and the relay ICE transport policy");
		s.when("they connect");
		auto dc = peers.pc1->createDataChannel("relay");
		s.expect(peers.waitConnected(15s), "4.1.1", "the peers connect");
		s.then("the selected local candidate is a relayed one");
		Candidate local, remote;
		s.expect(waitFor([&] { return peers.pc1->getSelectedCandidatePair(&local, &remote); }, 5s), "4.1.1",
		         "a candidate pair is selected");
		local.resolve();
		cout << "    selected local candidate: " << string(local) << endl;
		s.expect(local.type() == Candidate::Type::Relayed, "4.1.1",
		         "with the relay policy, only candidates from TURN servers are used");
#endif
	});
}

#if RTC_ENABLE_MEDIA

TestResult test_rfc8829_answer_mirrors_offer() {
	return run("RFC 8829", "The answer has the same m= sections in the same order as the offer", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("an offer with an audio track, a video track and a data channel");
		auto audio = peers.pc1->addTrack(audioTrack("a", Description::Direction::SendRecv));
		MediaPair video(peers);
		video.listen();
		video.addSender();
		auto dc = peers.pc1->createDataChannel("data");
		s.expect(peers.waitConnected(), "5.3.1", "a session is established");
		auto offer = peers.descriptions(1).front();
		auto answer = peers.descriptions(2).front();
		s.then("the answer mirrors the offer's m= sections and mids");
		s.expect(mediaCount(offer) == 3, "5.2.1", "the offer has one m= section per track and one for data");
		s.expect(mediaCount(answer) == mediaCount(offer), "5.3.1",
		         "the answer has as many m= sections as the offer");
		s.expect(mids(answer) == mids(offer), "5.3.1", "the m= sections are in the same order with the same mids");
	});
}

TestResult test_rfc8829_direction() {
	return run("RFC 8829", "The answer direction complements the offered direction", [](Story &s) {
		Peers peers;
		peers.create();
		MediaPair media(peers);
		s.given("peer 1 offers a sendonly video track");
		s.expect(media.start(), "5.3.1", "the track opens");
		auto answer = peers.descriptions(2).front();
		s.then("peer 2 answers recvonly");
		auto section = mediaSection(answer, 0);
		s.expect(findAttribute(section, "recvonly").has_value(), "5.3.1",
		         "a sendonly offer is answered with recvonly");
	});
}

TestResult test_rfc8829_subsequent_offer() {
	return run("RFC 8829", "A subsequent offer keeps the session id and increments the version", [](Story &s) {
		knownGap(s, "every generated description gets a new random sess-id and sess-version is always 0, instead of keeping the id and incrementing the version (src/description.cpp)");
		Peers peers;
		peers.create();
		MediaPair media(peers);
		s.given("an established session with a video track");
		s.expect(media.start(), "5.2.2", "the track opens");
		s.when("peer 1 adds an audio track and renegotiates");
		auto audio = peers.pc1->addTrack(audioTrack("a2", Description::Direction::SendOnly));
		peers.pc1->setLocalDescription();
		s.expect(waitFor([&] { return peers.descriptions(1).size() >= 2; }), "5.2.2",
		         "a new offer is created");
		auto first = peers.descriptions(1)[0];
		auto second = peers.descriptions(1)[1];
		s.then("the o= line keeps the session id and its version grows by one");
		auto o1 = words(originLine(first));
		auto o2 = words(originLine(second));
		s.expect(o1.size() == 6 && o2.size() == 6 && o1[1] == o2[1], "5.2.2",
		         "the session id is unchanged");
		s.expect(o1.size() == 6 && o2.size() == 6 && stoull(o2[2]) == stoull(o1[2]) + 1, "5.2.2",
		         "the session version is incremented by one");
		s.and_("the existing m= sections stay first and in the same order");
		auto before = mids(first);
		auto after = mids(second);
		s.expect(after.size() == before.size() + 1 && equal(before.begin(), before.end(), after.begin()),
		         "5.2.2", "existing m= sections keep their position and mid");
	});
}

TestResult test_rfc8829_max_bundle() {
	return run("RFC 8829", "With one transport for everything, other m= sections are bundle-only", [](Story &s) {
		knownGap(s, "offers give every m= section port 9 and no a=bundle-only; max-bundle wants port 0 and a=bundle-only on all m= sections but the first (changing it affects interop with peers that read port 0 as a removed section)");
		Peers peers;
		peers.create();
		s.given("an initial offer with a video track, an audio track and a data channel");
		MediaPair video(peers);
		video.listen();
		video.addSender();
		auto audio = peers.pc1->addTrack(audioTrack("a", Description::Direction::SendOnly));
		auto dc = peers.pc1->createDataChannel("data");
		s.expect(peers.waitConnected(), "5.2.1", "a session is established");
		auto offer = peers.descriptions(1).front();
		s.then("every m= section but the first is marked bundle-only with port 0");
		bool ok = mediaCount(offer) == 3;
		for (size_t i = 1; i < mediaCount(offer); ++i) {
			auto section = mediaSection(offer, i);
			auto m = words(section[0]);
			if (m.size() < 2 || m[1] != "0" || !findAttribute(section, "bundle-only"))
				ok = false;
		}
		s.expect(ok, "5.2.1",
		         "under the max-bundle policy, all m= sections except the first are bundle-only");
		auto first = words(mediaSection(offer, 0)[0]);
		s.expect(first.size() > 1 && first[1] != "0", "5.2.1", "the first m= section has a port");
	});
}

TestResult test_rfc8829_rtcp_mux_required() {
	return run("RFC 8829", "An offer without RTCP multiplexing is rejected under the require policy", [](Story &s) {
		knownGap(s, "a remote offer without a=rtcp-mux is accepted (the attribute is ignored when parsing) although RTCP is always multiplexed (src/description.cpp, src/impl/peerconnection.cpp)");
		Configuration config;
		config.disableAutoNegotiation = true;
		PeerConnection offerer(config);
		auto track = offerer.addTrack(audioTrack("a", Description::Direction::SendOnly));
		offerer.setLocalDescription(Description::Type::Offer);
		auto sdp = string(*offerer.localDescription());
		s.given("an offer for an audio track that does not support RTCP multiplexing");
		vector<string> kept;
		for (const auto &l : sdpLines(sdp))
			if (l != "a=rtcp-mux")
				kept.push_back(l);
		s.when("a peer that always multiplexes RTCP applies it");
		PeerConnection answerer;
		bool threw = false;
		try {
			answerer.setRemoteDescription(Description(joinSdp(kept), "offer"));
		} catch (const exception &) {
			threw = true;
		}
		s.then("the description is rejected");
		s.expect(threw, "4.1.1",
		         "with the require policy, negotiation fails if the remote side cannot multiplex RTCP");
		offerer.close();
		answerer.close();
	});
}

#endif
