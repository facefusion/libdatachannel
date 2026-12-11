/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 5764: DTLS Extension to Establish Keys for the Secure Real-time Transport Protocol (SRTP)
// (SRTP itself is RFC 3711)

#include "helpers/encoding.hpp"
#include "helpers/peers.hpp"
#include "helpers/rtp.hpp"
#include "helpers/track.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

#if RTC_ENABLE_MEDIA && STORY_HAVE_SOCKETS

using namespace rtc;
using namespace std;
using namespace story;

namespace {

const uint16_t USE_SRTP = 14;

optional<Hello> lastHello(WireTap &tap, uint8_t msgType) {
	optional<Hello> hello;
	for (const auto &d : tap.datagrams(Kind::Dtls))
		for (const auto &hs : parseDtlsHandshakes(d.data))
			if (hs.msgType == msgType && !hs.body.empty())
				if (auto h = parseHello(msgType, hs.body))
					hello = h;
	return hello;
}

// Protection profiles listed in a use_srtp extension
vector<uint16_t> srtpProfiles(const vector<uint8_t> &ext) {
	vector<uint16_t> profiles;
	if (ext.size() < 2)
		return profiles;
	size_t len = be16(ext.data());
	for (size_t i = 2; i + 1 < 2 + len && i + 1 < ext.size(); i += 2)
		profiles.push_back(be16(&ext[i]));
	return profiles;
}

} // namespace

TestResult test_rfc5764_use_srtp_negotiation() {
	return run("RFC 5764", "The DTLS handshake negotiates exactly one SRTP protection profile", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaPair media(peers);
		s.given("two peers negotiating a video track through a tap");
		s.expect(media.start(), "4.1", "the track opens");

		s.then("the ClientHello offers SRTP protection profiles in a use_srtp extension");
		auto client = lastHello(tap, 1);
		s.expect(client.has_value(), "4.1.1", "a ClientHello is seen on the wire");
		auto *clientExt = client->extension(USE_SRTP);
		s.expect(clientExt != nullptr, "4.1.1", "the ClientHello carries the use_srtp extension");
		auto offered = srtpProfiles(*clientExt);
		s.expect(!offered.empty(), "4.1.1", "at least one protection profile is offered");

		s.and_("the ServerHello selects exactly one of the offered profiles");
		auto server = lastHello(tap, 2);
		s.expect(server.has_value(), "4.1.1", "a ServerHello is seen on the wire");
		auto *serverExt = server->extension(USE_SRTP);
		s.expect(serverExt != nullptr, "4.1.1", "the ServerHello carries the use_srtp extension");
		auto selected = srtpProfiles(*serverExt);
		s.expect(selected.size() == 1, "4.1.1", "the server selects a single profile");
		s.expect(find(offered.begin(), offered.end(), selected[0]) != offered.end(), "4.1.1",
		         "the selected profile is one the client offered");
	});
}

TestResult test_rfc5764_media_is_encrypted() {
	return run("RFC 5764", "Media is protected with SRTP keyed by the DTLS handshake", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaPair media(peers);
		s.given("a video track negotiated through a tap");
		s.expect(media.start(), "4.2", "the track opens");

		vector<uint8_t> secret = toBytes("RFC5764-SECRET-PAYLOAD-0123456789");
		s.when("peer 1 sends an RTP packet with a recognizable payload");
		media.sendRtp(777, secret);
		s.expect(waitFor([&] { return !media.receiverInbox.rtp().empty(); }, 5s), "4.2",
		         "peer 2 receives the packet");
		auto received = media.receiverInbox.rtp().front();
		s.expect(contains(bytesOf(received), secret), "4.2",
		         "peer 2 decrypts the original payload");

		s.then("on the wire the RTP header is in the clear but the payload is encrypted");
		auto rtpOnWire = tap.datagrams(Kind::Rtp);
		s.expect(!rtpOnWire.empty(), "5.1.2", "SRTP packets are seen on the wire");
		bool leaked = false;
		bool found = false;
		for (const auto &d : rtpOnWire) {
			if (contains(d.data, secret))
				leaked = true;
			if (d.data.size() >= 12 && be16(&d.data[2]) == 777 &&
			    be32(&d.data[8]) == media.setup().ssrc) {
				found = true;
				s.expect(d.data.size() > received.size(), "4.2 (RFC 3711 3.1)",
				         "the SRTP packet carries an authentication tag");
			}
		}
		s.expect(found, "4.2 (RFC 3711 3.1)", "the RTP header (sequence number, SSRC) stays in the clear");
		s.expect(!leaked, "4.2 (RFC 3711 3.1)", "the payload is never sent in the clear");
	});
}

TestResult test_rfc5764_tampered_packet_rejected() {
	return run("RFC 5764", "A tampered SRTP packet is discarded", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaPair media(peers);
		s.given("a video track negotiated through a tap");
		s.expect(media.start(), "4.2", "the track opens");

		s.when("an attacker flips one payload bit of the SRTP packet with sequence number 2");
		tap.filter = [](int, vector<uint8_t> &d) {
			if (classify(d) == Kind::Rtp && d.size() > 14 && be16(&d[2]) == 2)
				d[13] ^= 0x01;
			return WireTap::Action::Forward;
		};
		for (uint16_t seq = 1; seq <= 3; ++seq)
			media.sendRtp(seq, {9, 9, 9, 9, 9, 9});
		waitFor([&] { return media.receiverInbox.rtp().size() >= 2; }, 3s);
		this_thread::sleep_for(300ms);

		s.then("peer 2 receives the intact packets but not the tampered one");
		auto received = media.receiverInbox.rtp();
		bool sawTampered = false;
		for (const auto &p : received)
			if (reinterpret_cast<const RtpHeader *>(p.data())->seqNumber() == 2)
				sawTampered = true;
		s.expect(received.size() == 2, "4.2 (RFC 3711 3.3)", "the intact packets are delivered");
		s.expect(!sawTampered, "4.2 (RFC 3711 3.3)",
		         "a packet failing authentication is discarded");
	});
}

TestResult test_rfc5764_replayed_packet_rejected() {
	return run("RFC 5764", "A replayed SRTP packet is discarded", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaPair media(peers);
		s.given("a video track negotiated through a tap");
		s.expect(media.start(), "4.2", "the track opens");

		s.when("an attacker replays every SRTP packet three times");
		tap.duplicate = [](int, const vector<uint8_t> &d) { return classify(d) == Kind::Rtp ? 3 : 0; };
		for (uint16_t seq = 1; seq <= 5; ++seq)
			media.sendRtp(seq, {7, 7, 7, 7});
		waitFor([&] { return media.receiverInbox.rtp().size() >= 5; }, 3s);
		this_thread::sleep_for(300ms);

		s.then("peer 2 receives each packet exactly once");
		s.expect(media.receiverInbox.rtp().size() == 5, "4.2 (RFC 3711 3.3.2)",
		         "replayed packets are rejected");
	});
}

TestResult test_rfc5764_srtcp() {
	return run("RFC 5764", "RTCP is protected as SRTCP", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaSetup setup;
		MediaPair media(peers, setup);
		auto config = make_shared<RtpPacketizationConfig>(setup.ssrc, setup.cname,
		                                                  setup.payloadType, 90000);
		s.given("a video track with sender reports, negotiated through a tap");
		s.expect(media.start(make_shared<RtcpSrReporter>(config)), "4.2", "the track opens");

		s.when("peer 1 sends RTP and the sender reports go out");
		for (uint16_t seq = 1; seq <= 25; ++seq) {
			media.sendRtp(seq, {1, 2, 3});
			this_thread::sleep_for(50ms);
		}
		waitFor([&] { return !media.receiverInbox.rtcpPackets(200).empty(); }, 5s);
		s.expect(!media.receiverInbox.rtcpPackets(200).empty(), "4.2", "peer 2 receives an SR");

		s.then("every RTCP packet on the wire is an encrypted SRTCP packet");
		auto rtcpOnWire = tap.datagrams(Kind::Rtcp);
		s.expect(!rtcpOnWire.empty(), "5.1.2", "SRTCP packets are seen on the wire");
		// The position of the E flag depends on the negotiated protection profile
		auto server = lastHello(tap, 2);
		auto *ext = server ? server->extension(USE_SRTP) : nullptr;
		auto profiles = ext ? srtpProfiles(*ext) : vector<uint16_t>{};
		s.expect(profiles.size() == 1, "4.1.1", "a protection profile was negotiated");
		size_t trailer;
		switch (profiles[0]) {
		case 0x0001: trailer = 4 + 10; break; // SRTP_AES128_CM_HMAC_SHA1_80: index, 80-bit tag
		case 0x0002: trailer = 4 + 4; break;  // SRTP_AES128_CM_HMAC_SHA1_32: index, 32-bit tag
		default: trailer = 4; break;          // AEAD profiles (RFC 7714): the index comes last
		}
		bool allEncrypted = true;
		bool cnameLeaked = false;
		for (const auto &d : rtcpOnWire) {
			// SRTCP: header | encrypted part | E | SRTCP index (31 bits) | authentication tag
			if (d.data.size() < 8 + trailer || !(d.data[d.data.size() - trailer] & 0x80))
				allEncrypted = false;
			if (contains(d.data, toBytes(setup.cname)))
				cnameLeaked = true;
		}
		s.expect(allEncrypted, "4.2 (RFC 3711 3.4)", "the SRTCP E flag marks every packet as encrypted");
		s.expect(!cnameLeaked, "4.2 (RFC 3711 3.4)", "the SDES CNAME is not visible on the wire");
	});
}

TestResult test_rfc5764_demultiplexing() {
	return run("RFC 5764", "STUN, DTLS and SRTP share one 5-tuple and are demultiplexed", [](Story &s) {
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		MediaPair media(peers);
		shared_ptr<DataChannel> remote;
		mutex m;
		peers.pc2->onDataChannel([&](shared_ptr<DataChannel> dc) {
			lock_guard lock(m);
			remote = dc;
		});
		s.given("a video track and a data channel negotiated through a tap");
		media.listen();
		media.addSender();
		auto local = peers.pc1->createDataChannel("demux");
		s.expect(media.open() && waitFor([&] {
			         lock_guard lock(m);
			         return remote && remote->isOpen();
		         }),
		         "5.1.2", "the track and the data channel open");
		atomic<int> messages = 0;
		remote->onMessage([&](message_variant) { ++messages; });

		s.when("peer 1 interleaves RTP packets and data channel messages");
		for (uint16_t seq = 1; seq <= 10; ++seq) {
			media.sendRtp(seq, {1, 2, 3});
			local->send("message");
		}

		s.then("peer 2 gets all of them, and the wire only shows STUN, DTLS and SRTP/SRTCP");
		s.expect(waitFor([&] { return media.receiverInbox.rtp().size() >= 10 && messages >= 10; }, 5s),
		         "5.1.2", "both media and data are delivered over the shared 5-tuple");
		bool sawStun = false, sawDtls = false, sawRtp = false, sawOther = false;
		for (const auto &d : tap.datagrams()) {
			sawStun |= d.kind == Kind::Stun;
			sawDtls |= d.kind == Kind::Dtls;
			sawRtp |= d.kind == Kind::Rtp;
			sawOther |= d.kind == Kind::Other;
		}
		s.expect(sawStun && sawDtls && sawRtp, "5.1.2",
		         "STUN, DTLS and SRTP packets all use the same 5-tuple");
		s.expect(!sawOther, "5.1.2",
		         "every packet starts with a byte in a range reserved for its protocol");
	});
}

#endif
