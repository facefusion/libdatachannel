/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 5761: Multiplexing RTP Data and Control Packets on a Single Port

#include "helpers/peers.hpp"
#include "helpers/sdp.hpp"
#include "helpers/track.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc5761_signaled() {
	return run("RFC 5761", "RTP/RTCP multiplexing is signaled in every RTP m= section", [](Story &s) {
		Peers peers;
		peers.create();
		MediaPair media(peers);
		s.given("a negotiated video track");
		s.expect(media.start(), "5.1.1", "the track opens");
		s.then("offer and answer carry a=rtcp-mux");
		s.expect(findAttribute(mediaSection(peers.descriptions(1).front(), 0), "rtcp-mux").has_value(),
		         "5.1.1", "the offer signals a=rtcp-mux");
		s.expect(findAttribute(mediaSection(peers.descriptions(2).front(), 0), "rtcp-mux").has_value(),
		         "5.1.1", "the answer accepts a=rtcp-mux");
	});
}

TestResult test_rfc5761_same_port() {
	return run("RFC 5761", "RTP and RTCP share one port and are told apart by payload type", [](Story &s) {
		requireSockets();
#if STORY_HAVE_SOCKETS
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaSetup setup;
		MediaPair media(peers, setup);
		auto config = make_shared<RtpPacketizationConfig>(setup.ssrc, setup.cname, setup.payloadType, 90000);
		s.given("a video track with sender reports, negotiated through a tap");
		s.expect(media.start(make_shared<RtcpSrReporter>(config)), "4", "the track opens");
		s.when("peer 1 sends RTP and sender reports");
		for (uint16_t seq = 1; seq <= 25; ++seq) {
			media.sendRtp(seq, {1, 2, 3});
			this_thread::sleep_for(50ms);
		}
		waitFor([&] { return !media.receiverInbox.rtcpPackets(200).empty(); }, 5s);
		s.then("both RTP and RTCP from peer 1 use the same 5-tuple");
		bool rtp = false, rtcp = false;
		for (const auto &d : tap.datagrams())
			if (d.from == 1) {
				rtp |= d.kind == Kind::Rtp;
				rtcp |= d.kind == Kind::Rtcp;
			}
		s.expect(rtp && rtcp, "4", "RTP and RTCP are multiplexed on one port");
		s.and_("the receiver tells them apart");
		s.expect(media.receiverInbox.rtp().size() == 25, "4", "every RTP packet is handled as RTP");
		s.expect(!media.receiverInbox.rtcpPackets(200).empty(), "4", "sender reports are handled as RTCP");
#endif
	});
}

TestResult test_rfc5761_payload_type_range() {
	return run("RFC 5761", "Payload types that collide with RTCP are not used", [](Story &s) {
		knownGap(s, "Description::Media::addRtpMap accepts payload types 64-95, which collide with RTCP packet types when multiplexed (src/description.cpp)");
		s.given("a video description with a codec on payload type 72");
		Description::Video video("v", Description::Direction::SendOnly);
		bool refused = false;
		try {
			video.addH264Codec(72);
		} catch (const exception &) {
			refused = true;
		}
		s.when("it is used with RTP/RTCP multiplexing");
		s.then("payload type 72 is refused, since with the marker bit it reads as RTCP SR (200)");
		s.expect(refused || !video.hasPayloadType(72), "4",
		         "payload types 64-95 cannot be used when RTP and RTCP are multiplexed");
	});
}

#endif
