/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 4588: RTP Retransmission Payload Format

#include "helpers/encoding.hpp"
#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/sdp.hpp"
#include "helpers/track.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std;
using namespace story;

namespace {

const SSRC PRIMARY = 1234;
const SSRC RTX = 5678;
const uint8_t PT = 96;
const uint8_t RTX_PT = 97;

MediaSetup rtxSetup() {
	MediaSetup setup;
	setup.ssrc = PRIMARY;
	setup.payloadType = PT;
	setup.rtxPayloadType = RTX_PT;
	setup.rtxSsrc = RTX;
	setup.receiverHandler = [] {
		auto session = make_shared<RtcpReceivingSession>();
		session->addToChain(make_shared<NackOnGap>(PRIMARY));
		return session;
	};
	return setup;
}

shared_ptr<MediaHandler> rtxSender(const MediaSetup &setup) {
	auto config = make_shared<RtpPacketizationConfig>(setup.ssrc, setup.cname, setup.payloadType, 90000);
	auto sr = make_shared<RtcpSrReporter>(config);
	sr->addToChain(make_shared<RtcpNackResponder>());
	return sr;
}

} // namespace

TestResult test_rfc4588_sdp() {
	return run("RFC 4588", "The retransmission stream is signaled with rtx and apt", [](Story &s) {
		Peers peers;
		peers.create();
		auto setup = rtxSetup();
		setup.receiverHandler = nullptr;
		MediaPair media(peers, setup);
		s.given("a video track with RTX enabled");
		s.expect(media.start(), "8", "the track opens");
		auto offer = mediaSection(peers.descriptions(1).front(), 0);
		s.then("the offer declares the rtx payload type, its associated payload type and the FID group");
		auto rtpmaps = findAttributes(offer, "rtpmap");
		s.expect(find(rtpmaps.begin(), rtpmaps.end(), "97 rtx/90000") != rtpmaps.end(), "8.1",
		         "the retransmission payload type is declared as rtx with the clock rate of the original");
		auto fmtps = findAttributes(offer, "fmtp");
		bool apt = false;
		for (const auto &f : fmtps)
			if (startsWith(f, "97 ") && f.find("apt=96") != string::npos)
				apt = true;
		s.expect(apt, "8.1", "the apt parameter associates the rtx payload type with the original");
		auto groups = findAttributes(offer, "ssrc-group");
		s.expect(find(groups.begin(), groups.end(), "FID 1234 5678") != groups.end(), "8.7",
		         "the original and retransmission SSRCs are grouped with FID");
	});
}

TestResult test_rfc4588_retransmission_on_the_wire() {
	return run("RFC 4588", "A lost packet is retransmitted in a separate RTX stream", [](Story &s) {
		requireSockets();
#if STORY_HAVE_SOCKETS
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		auto setup = rtxSetup();
		MediaPair media(peers, setup);
		s.given("a video track with RTX, negotiated through a tap");
		s.expect(media.start(rtxSender(setup)), "4", "the track opens");

		s.when("the network loses the first transmission of packets 3 and 5");
		atomic<int> dropped3 = 0, dropped5 = 0;
		tap.filter = [&](int from, vector<uint8_t> &d) {
			if (from == 1 && classify(d) == Kind::Rtp && be32(&d[8]) == PRIMARY) {
				uint16_t seq = be16(&d[2]);
				if (seq == 3 && dropped3++ == 0)
					return WireTap::Action::Drop;
				if (seq == 5 && dropped5++ == 0)
					return WireTap::Action::Drop;
			}
			return WireTap::Action::Forward;
		};
		vector<binary> sent;
		for (uint16_t seq = 1; seq <= 8; ++seq) {
			sent.push_back(makeRtp(PT, seq, 90000u + seq * 3000u, PRIMARY, {uint8_t(seq), 0xEE, 0xFF}));
			media.sender->send(sent.back());
			this_thread::sleep_for(20ms);
		}

		auto has = [&](uint16_t seq) {
			for (const auto &p : media.receiverInbox.rtp())
				if (reinterpret_cast<const RtpHeader *>(p.data())->seqNumber() == seq &&
				    reinterpret_cast<const RtpHeader *>(p.data())->ssrc() == PRIMARY)
					return true;
			return false;
		};
		s.then("the receiver recovers both packets with their original header and payload");
		s.expect(waitFor([&] { return has(3) && has(5); }, 5s), "4",
		         "the lost packets are recovered through retransmission");
		for (uint16_t seq : {3, 5}) {
			for (const auto &p : media.receiverInbox.rtp()) {
				auto *rtp = reinterpret_cast<const RtpHeader *>(p.data());
				if (rtp->seqNumber() != seq || rtp->ssrc() != PRIMARY)
					continue;
				s.expect(rtp->payloadType() == PT && rtp->timestamp() == 90000u + seq * 3000u, "4",
				         "the original payload type and timestamp are restored");
				s.expect(p == sent[seq - 1], "4", "the original packet is restored from the OSN");
			}
		}

		s.and_("on the wire the retransmissions use the RTX SSRC and payload type");
		vector<vector<uint8_t>> rtx;
		for (const auto &d : tap.datagrams(Kind::Rtp))
			if (d.from == 1 && be32(&d.data[8]) == RTX)
				rtx.push_back(d.data);
		s.expect(rtx.size() >= 2, "4", "retransmissions are sent on the RTX SSRC");
		bool rtxPt = true;
		set<uint32_t> timestamps;
		for (const auto &d : rtx) {
			if ((d[1] & 0x7F) != RTX_PT)
				rtxPt = false;
			timestamps.insert(be32(&d[4]));
		}
		s.expect(rtxPt, "4", "retransmissions use the rtx payload type");
		s.expect(timestamps.count(90000u + 3 * 3000u) && timestamps.count(90000u + 5 * 3000u), "4",
		         "a retransmission has the timestamp of the original packet");
		s.expect(be16(&rtx[1][2]) == uint16_t(be16(&rtx[0][2]) + 1), "4",
		         "the RTX stream has its own sequence numbers, incremented by one per retransmission");
#endif
	});
}

#endif
