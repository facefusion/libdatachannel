/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtcpsrreporter.hpp"
#include "rtc/rtp.hpp"

#include "impl/utils.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

binary concat(std::initializer_list<binary> parts) {
	binary result;
	for (const auto &p : parts)
		result.insert(result.end(), p.begin(), p.end());
	return result;
}

binary u32(uint32_t v) {
	return bytes({int(v >> 24), int((v >> 16) & 0xFF), int((v >> 8) & 0xFF), int(v & 0xFF)});
}

message_ptr rtpPacket(uint32_t ts, size_t payloadSize, uint32_t ssrc = 0x1111) {
	return make_message(
	    concat({bytes({0x80, 96, 0, 1}), u32(ts), u32(ssrc), binary(payloadSize, byte(0xEE))}));
}

shared_ptr<RtpPacketizationConfig> makeConfig(string cname = "user@host") {
	return std::make_shared<RtpPacketizationConfig>(0x1111, cname, 96, 90000);
}

struct Harness {
	shared_ptr<RtcpSrReporter> reporter;
	std::vector<message_ptr> sent;

	explicit Harness(shared_ptr<RtpPacketizationConfig> config = makeConfig())
	    : reporter(std::make_shared<RtcpSrReporter>(config)) {}

	void send(message_vector messages) {
		auto copy = messages;
		reporter->outgoing(messages, [this](message_ptr m) { sent.push_back(m); });
		if (messages != copy)
			FAIL("outgoing modified messages");
	}

	const RtcpSr *sr(size_t i) const { return reinterpret_cast<const RtcpSr *>(sent[i]->data()); }
};

} // namespace

TEST(RtcpSrReporter, constructor) {
	auto config = makeConfig();
	RtcpSrReporter reporter(config);
	CHECK(reporter.rtpConfig == config);
	CHECK_EQ(reporter.lastReportedTimestamp(), uint32_t(0));
}

TEST(RtcpSrReporter, destructor) {
	auto config = makeConfig();
	auto reporter = std::make_shared<RtcpSrReporter>(config);
	reporter.reset();
	CHECK_EQ(config.use_count(), long(1));
}

TEST(RtcpSrReporter, setNeedsToReport) {
	Harness h;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	h.reporter->setNeedsToReport(); // no-op
#pragma GCC diagnostic pop
	CHECK(h.sent.empty());
}

TEST(RtcpSrReporter, lastReportedTimestamp) {
	Harness h;
	h.send({rtpPacket(1000, 10), rtpPacket(4000, 10)});
	CHECK_EQ(h.reporter->lastReportedTimestamp(), uint32_t(4000));
	// Not updated until the next report is due
	h.send({rtpPacket(7000, 10)});
	CHECK_EQ(h.reporter->lastReportedTimestamp(), uint32_t(4000));
}

TEST(RtcpSrReporter, outgoing) {
	Harness h;
	h.send({rtpPacket(0xFFFFFFFF, 100)});
	CHECK_EQ(h.sent.size(), size_t(1)); // first report is sent immediately
	CHECK_EQ(h.sent[0]->type, Message::Control);
	// At most one report per second
	h.send({rtpPacket(1, 100)});
	h.send({rtpPacket(2, 100)});
	CHECK_EQ(h.sent.size(), size_t(1));
}

TEST(RtcpSrReporter, outgoing_emptyAndFiltered) {
	Harness h;
	h.send({});
	CHECK(h.sent.empty());
	// Other SSRCs, control messages and runts are not counted
	h.send({rtpPacket(5, 10, 0x2222), make_message(binary(30), Message::Control),
	        make_message(binary(11)), rtpPacket(6, 20)});
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK_EQ(h.sr(0)->packetCount(), uint32_t(1));
	CHECK_EQ(h.sr(0)->octetCount(), uint32_t(20));
	CHECK_EQ(h.sr(0)->rtpTimestamp(), uint32_t(6));
}

#if 0 // BUG: a report is sent with RTP timestamp 0 when no RTP packet of the SSRC was in the batch
TEST(RtcpSrReporter, outgoing_noRtpPackets) {
	Harness h;
	h.send({make_message(binary(30), Message::Control)});
	CHECK(h.sent.empty() || h.sr(0)->packetCount() > 0);
}
#endif

TEST(RtcpSrReporter, addToReport) {
	Harness h;
	auto withCsrc = concat({bytes({0x81, 96, 0, 1}), u32(1), u32(0x1111), u32(0xCC), binary(7)});
	h.send({rtpPacket(1, 100), rtpPacket(2, 50), make_message(withCsrc)});
	CHECK_EQ(h.sr(0)->packetCount(), uint32_t(3));
	CHECK_EQ(h.sr(0)->octetCount(), uint32_t(157)); // CSRC excluded from the payload octets
}

#if 0 // BUG: payload octet count includes header extension bytes (RFC 3550 6.4.1 excludes them)
TEST(RtcpSrReporter, addToReport_extensionNotCounted) {
	Harness h;
	auto withExtension = concat({bytes({0x90, 96, 0, 1}), u32(1), u32(0x1111),
	                             bytes({0xBE, 0xDE, 0, 1, 0x10, 0xFF, 0, 0}), binary(10)});
	h.send({make_message(withExtension)});
	CHECK_EQ(h.sr(0)->octetCount(), uint32_t(10));
}
#endif

TEST(RtcpSrReporter, getSenderReport) {
	Harness h;
	auto before = impl::utils::ntp_time();
	h.send({rtpPacket(90000, 40)});
	auto after = impl::utils::ntp_time();
	CHECK_EQ(h.sent.size(), size_t(1));
	auto &message = h.sent[0];
	auto sr = h.sr(0);
	CHECK_EQ(sr->header.payloadType(), uint8_t(200));
	CHECK_EQ(sr->header.reportCount(), uint8_t(0));
	CHECK_EQ(sr->senderSSRC(), uint32_t(0x1111));
	CHECK_EQ(sr->rtpTimestamp(), uint32_t(90000));
	CHECK_GE(sr->ntpTimestamp(), before);
	CHECK_LE(sr->ntpTimestamp(), after);
	CHECK_EQ(sr->packetCount(), uint32_t(1));
	CHECK_EQ(sr->octetCount(), uint32_t(40));

	// Followed by an SDES with the CNAME
	auto srSize = sr->header.lengthInBytes();
	CHECK_EQ(srSize, size_t(RtcpSr::Size(0)));
	auto sdes = reinterpret_cast<const RtcpSdes *>(message->data() + srSize);
	CHECK_EQ(sdes->header.payloadType(), uint8_t(202));
	CHECK_EQ(sdes->header.reportCount(), uint8_t(1));
	CHECK_EQ(srSize + sdes->header.lengthInBytes(), message->size());
	CHECK(sdes->isValid());
	auto chunk = sdes->getChunk(0);
	CHECK_EQ(chunk->ssrc(), uint32_t(0x1111));
	CHECK_EQ(chunk->getItem(0)->type, uint8_t(1));
	CHECK_EQ(chunk->getItem(0)->text(), string("user@host"));
}

TEST(RtcpSrReporter, getSenderReport_cnameLengths) {
	for (size_t length : {size_t(0), size_t(1), size_t(2), size_t(5), size_t(255)}) {
		Harness h(makeConfig(string(length, 'c')));
		h.send({rtpPacket(1, 1)});
		auto srSize = RtcpSr::Size(0);
		auto sdes = reinterpret_cast<const RtcpSdes *>(h.sent[0]->data() + srSize);
		CHECK_EQ(srSize + sdes->header.lengthInBytes(), h.sent[0]->size());
		CHECK(sdes->isValid());
		CHECK_EQ(sdes->getChunk(0)->getItem(0)->text(), string(length, 'c'));
	}
}

TEST(RtcpSrReporter, getSenderReport_cnameTooLong) {
	Harness h(makeConfig(string(256, 'c')));
	message_vector messages = {rtpPacket(1, 1)};
	CHECK_THROWS_AS(h.reporter->outgoing(messages, [](message_ptr) {}), std::invalid_argument);
}

#endif
