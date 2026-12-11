/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8837: Differentiated Services Code Point (DSCP) Packet Markings for WebRTC QoS

#include "helpers/encoding.hpp"
#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#if RTC_ENABLE_MEDIA && STORY_HAVE_SOCKETS

using namespace rtc;
using namespace std;
using namespace story;

namespace {

// RFC 8837 Table 1: recommended DSCP values per flow type and priority
struct Column {
	string priority;
	set<int> audio, video, data;
};

const vector<Column> TABLE = {
    {"very-low", {8}, {8}, {8}},
    {"low", {0}, {0}, {0}},
    {"medium", {46}, {36, 38}, {10}},
    {"high", {46}, {34, 36}, {18}},
};

string join(const set<int> &values) {
	string out;
	for (int v : values)
		out += (out.empty() ? "" : ",") + to_string(v);
	return out;
}

} // namespace

TestResult test_rfc8837_markings() {
	return run("RFC 8837", "Audio, video and data are marked with DSCPs of one priority level", [](Story &s) {
		knownGap(s, "audio RTP leaves marked AF42 (36) instead of EF (46): DtlsSrtpTransport::sendMedia copies the packet with make_message(size, orig), which does not copy dscp (src/message.cpp), so the AF42 fallback applies to all media");
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		shared_ptr<Track> audioReceiver, videoReceiver;
		shared_ptr<DataChannel> remote;
		mutex m;
		peers.pc2->onTrack([&](shared_ptr<Track> t) {
			lock_guard lock(m);
			(t->mid() == "audio" ? audioReceiver : videoReceiver) = t;
		});
		peers.pc2->onDataChannel([&](shared_ptr<DataChannel> dc) {
			lock_guard lock(m);
			remote = dc;
		});
		Description::Audio audio("audio", Description::Direction::SendOnly);
		audio.addOpusCodec(111);
		audio.addSSRC(1111, "cname");
		Description::Video video("video", Description::Direction::SendOnly);
		video.addH264Codec(96);
		video.addSSRC(2222, "cname");
		s.given("an audio track, a video track and a data channel through a tap that reads DSCP marks");
		auto audioSender = peers.pc1->addTrack(audio);
		auto videoSender = peers.pc1->addTrack(video);
		auto local = peers.pc1->createDataChannel("data");
		s.expect(waitFor([&] {
			         lock_guard lock(m);
			         return audioReceiver && videoReceiver && remote && audioReceiver->isOpen() &&
			                videoReceiver->isOpen() && remote->isOpen() && local->isOpen();
		         }),
		         "5", "everything opens");
		tap.clear();

		s.when("peer 1 sends audio, video and data");
		for (uint16_t seq = 1; seq <= 10; ++seq) {
			audioSender->send(makeRtp(111, seq, seq * 960u, 1111, {1, 2, 3}));
			videoSender->send(makeRtp(96, seq, seq * 3000u, 2222, {4, 5, 6}));
			local->send("data " + to_string(seq));
		}
		this_thread::sleep_for(500ms);

		map<string, set<int>> marks;
		for (const auto &d : tap.datagrams()) {
			if (d.from != 1 || d.dscp < 0)
				continue;
			if (d.kind == Kind::Rtp && be32(&d.data[8]) == 1111)
				marks["audio"].insert(d.dscp);
			else if (d.kind == Kind::Rtp && be32(&d.data[8]) == 2222)
				marks["video"].insert(d.dscp);
			else if (d.kind == Kind::Dtls && d.data[0] == 23)
				marks["data"].insert(d.dscp);
		}
		cout << "    DSCP audio=" << join(marks["audio"]) << " video=" << join(marks["video"])
		     << " data=" << join(marks["data"]) << endl;

		s.then("every packet of a flow carries the same DSCP");
		s.expect(marks["audio"].size() == 1 && marks["video"].size() == 1 && marks["data"].size() == 1,
		         "5", "a flow is marked consistently");
		s.and_("the three markings belong to the same priority column of Table 1");
		bool matched = false;
		for (const auto &col : TABLE) {
			if (col.audio.count(*marks["audio"].begin()) && col.video.count(*marks["video"].begin()) &&
			    col.data.count(*marks["data"].begin())) {
				matched = true;
				cout << "    priority: " << col.priority << endl;
			}
		}
		s.expect(matched, "5", "audio, video and data follow the recommended values of one priority");
	});
}

#endif
