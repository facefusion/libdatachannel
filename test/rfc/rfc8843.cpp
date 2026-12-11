/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8843: Negotiating Media Multiplexing Using the Session Description Protocol (BUNDLE)

#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/sdp.hpp"
#include "helpers/track.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std;
using namespace story;

namespace {

vector<string> mids(const string &sdp) {
	vector<string> out;
	for (size_t i = 0; i < mediaCount(sdp); ++i)
		out.push_back(findAttribute(mediaSection(sdp, i), "mid").value_or(""));
	return out;
}

vector<string> bundleGroup(const string &sdp) {
	vector<string> out;
	for (const auto &g : findAttributes(sessionSection(sdp), "group")) {
		istringstream in(g);
		string w;
		in >> w;
		if (w != "BUNDLE")
			continue;
		while (in >> w)
			out.push_back(w);
	}
	return out;
}

struct Session {
	Peers peers;
	shared_ptr<Track> audioSender, videoSender;
	shared_ptr<Track> audioReceiver, videoReceiver;
	Inbox audioInbox, videoInbox;
	shared_ptr<DataChannel> local;
	shared_ptr<DataChannel> remote;
	mutex m;

	bool start() {
		peers.create();
		peers.pc2->onTrack([this](shared_ptr<Track> t) {
			lock_guard lock(m);
			if (t->mid() == "audio") {
				audioReceiver = t;
				t->onMessage([this](binary b) { audioInbox.push(std::move(b)); }, nullptr);
			} else {
				videoReceiver = t;
				t->onMessage([this](binary b) { videoInbox.push(std::move(b)); }, nullptr);
			}
		});
		peers.pc2->onDataChannel([this](shared_ptr<DataChannel> dc) {
			lock_guard lock(m);
			remote = dc;
		});
		Description::Audio audio("audio", Description::Direction::SendOnly);
		audio.addOpusCodec(111);
		audio.addSSRC(1111, "cname");
		Description::Video video("video", Description::Direction::SendOnly);
		video.addH264Codec(96);
		video.addSSRC(2222, "cname");
		audioSender = peers.pc1->addTrack(audio);
		videoSender = peers.pc1->addTrack(video);
		local = peers.pc1->createDataChannel("data");
		return waitFor([this] {
			lock_guard lock(m);
			return audioReceiver && videoReceiver && remote && audioReceiver->isOpen() &&
			       videoReceiver->isOpen() && remote->isOpen() && local->isOpen();
		});
	}
};

} // namespace

TestResult test_rfc8843_bundle_group() {
	return run("RFC 8843", "Offer and answer bundle every m= section in one group", [](Story &s) {
		Session session;
		s.given("an offer with an audio track, a video track and a data channel");
		s.expect(session.start(), "7", "everything opens");
		auto offer = session.peers.descriptions(1).front();
		auto answer = session.peers.descriptions(2).front();
		s.then("both carry a BUNDLE group listing every mid, the offerer's tag first");
		s.expect(bundleGroup(offer) == mids(offer), "7.2", "the offer bundles all m= sections");
		s.expect(bundleGroup(answer) == mids(answer), "7.3", "the answer accepts the whole bundle");
		s.expect(!bundleGroup(offer).empty() && bundleGroup(offer)[0] == mids(offer)[0], "7.2",
		         "the first mid in the group is the offerer's BUNDLE tag");
	});
}

TestResult test_rfc8843_single_transport() {
	return run("RFC 8843", "Bundled media and data share a single transport", [](Story &s) {
		Session session;
		session.peers.config1.bindAddress = "127.0.0.1";
		session.peers.config2.bindAddress = "127.0.0.1";
		s.given("two peers on 127.0.0.1 bundling audio, video and data");
		s.expect(session.start(), "7", "everything opens");
		s.then("each peer gathered candidates for a single transport");
		set<pair<string, uint16_t>> addresses;
		for (auto c : session.peers.localCandidates(1)) {
			c.resolve();
			addresses.insert({c.address().value_or(""), c.port().value_or(0)});
		}
		s.expect(addresses.size() == 1, "10.1",
		         "one set of ICE candidates is used for the whole bundle");
		s.and_("audio, video and data all flow over it");
		atomic<int> messages = 0;
		session.remote->onMessage([&](message_variant) { ++messages; });
		session.local->send("data");
		session.audioSender->send(makeRtp(111, 1, 960, 1111, {1}));
		session.videoSender->send(makeRtp(96, 1, 3000, 2222, {2}));
		s.expect(waitFor([&] {
			         return messages > 0 && !session.audioInbox.rtp().empty() &&
			                !session.videoInbox.rtp().empty();
		         }, 5s),
		         "9", "media and data share the 5-tuple");
	});
}

TestResult test_rfc8843_rtp_demultiplexing() {
	return run("RFC 8843", "RTP packets of bundled tracks are routed by SSRC", [](Story &s) {
		Session session;
		s.given("a bundle with an audio track (SSRC 1111) and a video track (SSRC 2222)");
		s.expect(session.start(), "9.2", "everything opens");
		s.when("peer 1 interleaves 10 audio and 10 video packets");
		for (uint16_t seq = 1; seq <= 10; ++seq) {
			session.audioSender->send(makeRtp(111, seq, seq * 960u, 1111, {0xA}));
			session.videoSender->send(makeRtp(96, seq, seq * 3000u, 2222, {0xB}));
		}
		waitFor([&] {
			return session.audioInbox.rtp().size() >= 10 && session.videoInbox.rtp().size() >= 10;
		}, 5s);
		s.then("each track receives exactly its own packets");
		auto onlySsrc = [](const vector<binary> &packets, SSRC ssrc) {
			for (const auto &p : packets)
				if (reinterpret_cast<const RtpHeader *>(p.data())->ssrc() != ssrc)
					return false;
			return true;
		};
		auto audio = session.audioInbox.rtp();
		auto video = session.videoInbox.rtp();
		s.expect(audio.size() == 10 && onlySsrc(audio, 1111), "9.2",
		         "the audio track gets the audio SSRC only");
		s.expect(video.size() == 10 && onlySsrc(video, 2222), "9.2",
		         "the video track gets the video SSRC only");
	});
}

TestResult test_rfc8843_unique_payload_types() {
	return run("RFC 8843", "A payload type maps to a single codec across the bundle", [](Story &s) {
		Session session;
		s.given("a bundle with an audio and a video track");
		s.expect(session.start(), "9.1", "everything opens");
		auto offer = session.peers.descriptions(1).front();
		s.then("no payload type is used by two m= sections with different codecs");
		map<string, string> codecs;
		bool unique = true;
		for (size_t i = 0; i < mediaCount(offer); ++i)
			for (const auto &rtpmap : findAttributes(mediaSection(offer, i), "rtpmap")) {
				auto space = rtpmap.find(' ');
				auto pt = rtpmap.substr(0, space);
				auto codec = rtpmap.substr(space + 1);
				if (codecs.count(pt) && codecs[pt] != codec)
					unique = false;
				codecs[pt] = codec;
			}
		s.expect(unique, "9.1", "the same payload type is never bound to different codecs");
	});
}

#endif
