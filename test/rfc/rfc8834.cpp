/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8834: Media Transport and Use of RTP in WebRTC
// (RTCP as specified by RFC 3550, feedback as specified by RFC 4585)

#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/track.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std;
using namespace story;

TestResult test_rfc8834_rtp_delivery() {
	return run("RFC 8834", "RTP packets sent on a track reach the remote track unchanged", [](Story &s) {
		Peers peers;
		peers.create();
		MediaPair media(peers);
		s.given("a negotiated sendonly video track");
		s.expect(media.start(), "4.1", "the track opens on both peers");

		s.when("peer 1 sends 20 RTP packets");
		vector<binary> sent;
		for (uint16_t seq = 100; seq < 120; ++seq) {
			vector<uint8_t> payload = {uint8_t(seq), 0xAB, 0xCD, uint8_t(seq >> 8)};
			sent.push_back(makeRtp(96, seq, seq * 3000u, media.setup().ssrc, payload));
			media.sender->send(sent.back());
		}

		s.then("peer 2 receives every packet, header and payload unchanged");
		waitFor([&] { return media.receiverInbox.rtp().size() >= sent.size(); }, 5s);
		auto received = media.receiverInbox.rtp();
		s.expect(received.size() == sent.size(), "4.1", "every RTP packet is delivered");
		bool identical = true;
		for (size_t i = 0; i < min(sent.size(), received.size()); ++i)
			if (sent[i] != received[i])
				identical = false;
		s.expect(identical, "4.1", "RTP headers and payloads are delivered as sent");
	});
}

TestResult test_rfc8834_sender_report() {
	return run("RFC 8834", "A sender reports with RTCP SR and SDES CNAME in a compound packet", [](Story &s) {
		Peers peers;
		peers.create();
		MediaSetup setup;
		MediaPair media(peers, setup);
		auto config = make_shared<RtpPacketizationConfig>(setup.ssrc, setup.cname, setup.payloadType,
		                                                  90000);
		s.given("a sender using the RTCP sender report handler");
		s.expect(media.start(make_shared<RtcpSrReporter>(config)), "4.1", "the track opens");

		s.when("peer 1 sends RTP for more than one reporting interval");
		for (uint16_t seq = 1; seq <= 30; ++seq) {
			media.sendRtp(seq, {1, 2, 3, 4});
			this_thread::sleep_for(50ms);
		}

		s.then("peer 2 receives a compound RTCP packet starting with an SR and carrying SDES CNAME");
		waitFor([&] { return !media.receiverInbox.rtcpPackets(200).empty(); }, 5s);
		auto compounds = media.receiverInbox.rtcp();
		s.expect(!compounds.empty(), "4.1", "the sender emits RTCP");
		bool compoundOk = false;
		for (const auto &c : compounds) {
			auto *first = reinterpret_cast<const RtcpHeader *>(c.data());
			if (first->payloadType() == 200 || first->payloadType() == 201)
				compoundOk = true;
		}
		s.expect(compoundOk, "4.1 (RFC 3550 6.1)",
		         "a compound RTCP packet starts with an SR or RR");
		auto srs = media.receiverInbox.rtcpPackets(200);
		s.expect(!srs.empty(), "4.1", "a sender report is sent");
		auto *sr = reinterpret_cast<const RtcpSr *>(srs.back().data());
		s.expect(sr->senderSSRC() == setup.ssrc, "4.1 (RFC 3550 6.4.1)",
		         "the SR carries the SSRC of the media sender");
		s.expect(sr->packetCount() > 0 && sr->octetCount() > 0, "4.1 (RFC 3550 6.4.1)",
		         "the SR counts the packets and payload octets sent");
		auto sdes = media.receiverInbox.rtcpPackets(202);
		s.expect(!sdes.empty(), "4.9", "the compound packet includes an SDES CNAME");
		string sdesBytes(reinterpret_cast<const char *>(sdes.back().data()), sdes.back().size());
		s.expect(sdesBytes.find(setup.cname) != string::npos, "4.9",
		         "the SDES CNAME matches the CNAME signaled in SDP");
	});
}

TestResult test_rfc8834_receiver_report() {
	return run("RFC 8834", "A receiver reports reception statistics with RTCP RR", [](Story &s) {
		knownGap(s, "RtcpReceivingSession sends receiver reports with the media sender's SSRC as packet sender, and the RFC 3550 A.1 sequence state is never initialized on the first packet (mGreatestSeqNo is never set): the extended highest sequence number, cycle count and loss count in the report block are wrong (src/rtcpreceivingsession.cpp, pushRR and updateSeq)");
		Peers peers;
		peers.create();
		MediaSetup setup;
		setup.receiverHandler = [] { return make_shared<RtcpReceivingSession>(); };
		MediaPair media(peers, setup);
		auto config = make_shared<RtpPacketizationConfig>(setup.ssrc, setup.cname, setup.payloadType,
		                                                  90000);
		s.given("a sender with SR reports and a receiver with an RTCP receiving session");
		s.expect(media.start(make_shared<RtcpSrReporter>(config)), "4.1", "the track opens");

		s.when("peer 1 sends RTP with sequence numbers 65500 to 65569, wrapping around once");
		for (int i = 0; i < 70; ++i) {
			media.sendRtp(uint16_t(65500 + i), {1, 2, 3, 4}, 1000u + i * 3000u);
			this_thread::sleep_for(30ms);
		}

		s.then("peer 1 receives a receiver report describing the stream it sends");
		waitFor([&] { return !media.senderInbox.rtcpPackets(201).empty(); }, 5s);
		auto rrs = media.senderInbox.rtcpPackets(201);
		s.expect(!rrs.empty(), "4.1", "the receiver sends receiver reports");
		auto *rr = reinterpret_cast<const RtcpRr *>(rrs.back().data());
		s.expect(rr->header.reportCount() >= 1, "4.1 (RFC 3550 6.4.2)",
		         "the receiver report contains a report block");
		s.expect(rr->senderSSRC() != setup.ssrc, "4.1 (RFC 3550 6.4.2)",
		         "the RR is sent with the receiver's own SSRC, not the SSRC of the media sender");
		auto *block = rr->getReportBlock(0);
		s.expect(block->getSSRC() == setup.ssrc, "4.1 (RFC 3550 6.4.1)",
		         "the report block is about the media sender's SSRC");
		uint32_t extended = block->extendedHighestSeqNo();
		s.expect((extended >> 16) == 1, "4.1 (RFC 3550 6.4.1)",
		         "the extended highest sequence number counts one wrap-around in its high 16 bits");
		s.expect((extended & 0xFFFF) >= 30 && (extended & 0xFFFF) <= 33, "4.1 (RFC 3550 6.4.1)",
		         "the low 16 bits hold the highest sequence number received");
		s.expect(block->getPacketsLostCount() == 0, "4.1 (RFC 3550 6.4.1)",
		         "no packet is reported lost on a lossless path");
	});
}

TestResult test_rfc8834_picture_loss_indication() {
	return run("RFC 8834", "A receiver can ask the sender for a new keyframe with RTCP PLI", [](Story &s) {
		Peers peers;
		peers.create();
		MediaSetup setup;
		setup.receiverHandler = [] { return make_shared<RtcpReceivingSession>(); };
		MediaPair media(peers, setup);
		atomic<int> plis = 0;
		s.given("a sender that handles PLI and a receiver with an RTCP receiving session");
		s.expect(media.start(make_shared<PliHandler>([&plis] { ++plis; })), "5.1.2",
		         "the track opens");
		auto offer = peers.descriptions(1).front();
		s.expect(offer.find("a=rtcp-fb:96 nack pli") != string::npos, "5.1.2",
		         "the offer advertises PLI support for the video codec");
		for (uint16_t seq = 1; seq <= 3; ++seq)
			media.sendRtp(seq, {1, 2, 3});
		waitFor([&] { return media.receiverInbox.rtp().size() >= 3; }, 3s);

		s.when("the receiving application requests a keyframe");
		media.receiver->requestKeyframe();

		s.then("the sender is told that a picture was lost");
		s.expect(waitFor([&] { return plis > 0; }, 5s), "5.1.2",
		         "the PLI reaches the sender's media handler");
	});
}

TestResult test_rfc8834_cname_in_sdp() {
	return run("RFC 8834", "Every sent SSRC is signaled with its RTCP CNAME", [](Story &s) {
		Peers peers;
		peers.create();
		MediaPair media(peers);
		s.given("a sendonly video track with an SSRC and a CNAME");
		s.expect(media.start(), "4.9", "the track opens");
		s.then("the offer associates the SSRC with the CNAME");
		auto offer = peers.descriptions(1).front();
		string expected =
		    "a=ssrc:" + to_string(media.setup().ssrc) + " cname:" + media.setup().cname;
		s.expect(offer.find(expected) != string::npos, "4.9",
		         "the SSRC is signaled with its CNAME");
	});
}

#endif
