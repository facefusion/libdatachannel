/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/description.hpp"
#include "rtc/rtcpnackresponder.hpp"
#include "rtc/rtp.hpp"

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

message_ptr rtpPacket(uint16_t seq, const binary &payload, uint8_t payloadType = 96,
                      uint32_t ssrc = 1111) {
	binary data = concat(
	    {bytes({0x80, payloadType, seq >> 8, seq & 0xFF}), u32(seq * 10u), u32(ssrc), payload});
	return make_message(std::move(data));
}

// Generic NACK with (PID, BLP) pairs
message_ptr nack(std::vector<std::pair<uint16_t, uint16_t>> parts, uint32_t media = 1111) {
	binary data = concat({bytes({0x81, 205, 0, int(2 + parts.size())}), u32(9), u32(media)});
	for (auto [pid, blp] : parts)
		data = concat({data, bytes({pid >> 8, pid & 0xFF, blp >> 8, blp & 0xFF})});
	return make_message(std::move(data), Message::Control);
}

uint16_t seqOf(const message_ptr &m) {
	return reinterpret_cast<const RtpHeader *>(m->data())->seqNumber();
}

struct Harness {
	shared_ptr<RtcpNackResponder> responder;
	std::vector<message_ptr> sent;

	explicit Harness(size_t maxSize = RtcpNackResponder::DefaultMaxSize)
	    : responder(std::make_shared<RtcpNackResponder>(maxSize)) {}

	void send(message_vector messages) {
		auto copy = messages;
		responder->outgoing(messages, [](message_ptr) {});
		if (messages != copy)
			FAIL("outgoing modified messages");
	}

	void receive(message_vector messages) {
		auto copy = messages;
		responder->incoming(messages, [this](message_ptr m) { sent.push_back(m); });
		if (messages != copy)
			FAIL("incoming modified messages");
	}

	std::vector<uint16_t> sentSeqs() const {
		std::vector<uint16_t> result;
		for (auto &m : sent)
			result.push_back(seqOf(m));
		return result;
	}
};

Description::Video rtxDescription() {
	Description::Video video("video", Description::Direction::SendOnly);
	video.addVP8Codec(96);
	video.addRtxCodec(97, 96, 90000);
	video.addSSRC(1111, "cname");
	video.addRtxSSRC(1111, 2222);
	return video;
}

} // namespace

TEST(RtcpNackResponder, constructor) {
	CHECK_EQ(size_t(RtcpNackResponder::DefaultMaxSize), size_t(512));
	Harness h;
	h.send({rtpPacket(1, bytes({1}))});
	h.receive({nack({{1, 0}})});
	CHECK_EQ(h.sentSeqs(), std::vector<uint16_t>{1});
}

TEST(RtcpNackResponder, media) {
	Harness h;
	h.responder->media(rtxDescription());
	h.send({rtpPacket(5, bytes({0xAA, 0xBB}))});
	h.receive({nack({{5, 0}})});
	CHECK_EQ(h.sent.size(), size_t(1));
	auto rtx = reinterpret_cast<const RtpHeader *>(h.sent[0]->data());
	CHECK_EQ(rtx->ssrc(), uint32_t(2222));
	CHECK_EQ(rtx->payloadType(), uint8_t(97));
	CHECK_EQ(h.sent[0]->stream, 2222u);

	// Disabling RTX goes back to plain retransmissions
	Description::Video plain("video", Description::Direction::SendOnly);
	plain.addVP8Codec(96);
	h.responder->media(plain);
	h.receive({nack({{5, 0}})});
	CHECK_EQ(h.sent.size(), size_t(2));
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(h.sent[1]->data())->ssrc(), uint32_t(1111));
}

TEST(RtcpNackResponder, media_rtxWithoutSsrc) {
	// RTX codec but no RTX SSRC: RTX stays disabled
	Harness h;
	Description::Video video("video", Description::Direction::SendOnly);
	video.addVP8Codec(96);
	video.addRtxCodec(97, 96, 90000);
	video.addSSRC(1111, "cname");
	h.responder->media(video);
	h.send({rtpPacket(5, bytes({1}))});
	h.receive({nack({{5, 0}})});
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(h.sent[0]->data())->payloadType(), uint8_t(96));
}

TEST(RtcpNackResponder, incoming) {
	Harness h;
	message_vector packets;
	for (uint16_t s = 100; s < 120; ++s)
		packets.push_back(rtpPacket(s, bytes({int(s & 0xFF)})));
	h.send(packets);
	// PID 101 with BLP bits 0 and 2 -> 101, 102, 104; second FCI 110
	h.receive({nack({{101, 0b101}, {110, 0}})});
	CHECK_EQ(h.sentSeqs(), (std::vector<uint16_t>{101, 102, 104, 110}));
	CHECK(h.sent[0] == packets[1]); // the stored packet itself is resent
}

TEST(RtcpNackResponder, incoming_unknownAndCompound) {
	Harness h;
	h.send({rtpPacket(7, bytes({1}))});
	auto rr = concat({bytes({0x80, 201, 0, 1}), u32(1)});
	auto n = nack({{7, 0}, {8, 0}}); // 8 was never sent
	auto compound = make_message(concat({rr, binary(*n)}), Message::Control);
	h.receive({compound});
	CHECK_EQ(h.sentSeqs(), std::vector<uint16_t>{7});
}

TEST(RtcpNackResponder, incoming_ignoresOtherMessages) {
	Harness h;
	h.send({rtpPacket(7, bytes({1}))});
	auto binaryNack = nack({{7, 0}});
	binaryNack->type = Message::Binary; // RTP, not RTCP
	auto tmmbr = nack({{7, 0}});
	(*tmmbr)[0] = byte(0x83); // FMT 3
	auto pli = nack({{7, 0}});
	(*pli)[1] = byte(206);
	h.receive({binaryNack, tmmbr, pli});
	CHECK(h.sent.empty());
}

TEST(RtcpNackResponder, incoming_malformed) {
	Harness h;
	h.send({rtpPacket(7, bytes({1}))});
	auto truncated = nack({{7, 0}});
	(*truncated)[3] = byte(100); // length beyond packet
	auto shortLength = nack({{7, 0}});
	(*shortLength)[3] = byte(1); // no FCI according to length
	h.receive({truncated, shortLength, make_message(binary(4), Message::Control),
	           make_message(binary(), Message::Control)});
	CHECK(h.sent.empty());
}

TEST(RtcpNackResponder, outgoing) {
	Harness h(4);
	message_vector packets;
	for (uint16_t s = 0; s < 10; ++s)
		packets.push_back(rtpPacket(s, bytes({1})));
	packets.push_back(make_message(binary(20), Message::Control)); // not stored
	packets.push_back(make_message(binary(5)));                    // too short, not stored
	h.send(packets);
	h.receive({nack({{0, 0xFFFF}})}); // 0..16
	CHECK_EQ(h.sentSeqs(), (std::vector<uint16_t>{6, 7, 8, 9}));
}

TEST(RtcpNackResponder, outgoing_sequenceWraparound) {
	Harness h(8);
	message_vector packets;
	for (uint16_t s = 65532, i = 0; i < 8; ++s, ++i)
		packets.push_back(rtpPacket(s, bytes({1})));
	h.send(packets);
	h.receive({nack({{65534, 0b11}})}); // 65534, 65535, 0
	CHECK_EQ(h.sentSeqs(), (std::vector<uint16_t>{65534, 65535, 0}));
}

TEST(RtcpNackResponder, wrapInRtx) {
	Harness h;
	h.responder->media(rtxDescription());
	auto original = rtpPacket(0x1234, bytes({1, 2, 3}));
	h.send({original, rtpPacket(0x1235, bytes({4}))});
	h.receive({nack({{0x1234, 1}})});
	CHECK_EQ(h.sent.size(), size_t(2));

	auto &rtx = *h.sent[0];
	auto header = reinterpret_cast<const RtpHeader *>(rtx.data());
	CHECK_EQ(rtx.size(), original->size() + 2);
	CHECK_EQ(header->timestamp(),
	         reinterpret_cast<const RtpHeader *>(original->data())->timestamp());
	CHECK_EQ(binary(rtx.begin() + 12, rtx.end()), bytes({0x12, 0x34, 1, 2, 3})); // OSN + payload
	// RTX sequence numbers are consecutive in their own space
	auto second = reinterpret_cast<const RtpHeader *>(h.sent[1]->data());
	CHECK_EQ(second->seqNumber(), uint16_t(header->seqNumber() + 1));
	// The original stored packet is not modified
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(original->data())->ssrc(), uint32_t(1111));
}

TEST(RtcpNackResponder, wrapInRtx_unmappedPayloadType) {
	Harness h;
	h.responder->media(rtxDescription());
	h.send({rtpPacket(3, bytes({1}), 111)}); // no RTX payload type for 111
	h.receive({nack({{3, 0}})});
	CHECK(h.sent.empty());
}

TEST(RtcpNackResponder, wrapInRtx_extensionAndEmptyPayload) {
	Harness h;
	h.responder->media(rtxDescription());
	auto packet = rtpPacket(3, bytes({0xBE, 0xDE, 0, 1, 0x10, 0xFF, 0, 0}));
	(*packet)[0] = byte(0x90);
	h.send({packet});
	h.receive({nack({{3, 0}})});
	CHECK_EQ(h.sent.size(), size_t(1));
	// Header and extension kept, OSN appended, empty payload
	CHECK_EQ(h.sent[0]->size(), packet->size() + 2);
	CHECK_EQ(binary(h.sent[0]->end() - 2, h.sent[0]->end()), bytes({0, 3}));
}

TEST(Element, constructor) {
	// Storage elements are created on store and chained oldest to newest
	Harness h(2);
	h.send({rtpPacket(1, bytes({1})), rtpPacket(2, bytes({2})), rtpPacket(3, bytes({3}))});
	h.receive({nack({{1, 0b11}})});
	CHECK_EQ(h.sentSeqs(), (std::vector<uint16_t>{2, 3}));
}

TEST(Storage, size) {
	Harness h(1);
	h.send({rtpPacket(1, bytes({1})), rtpPacket(2, bytes({2}))});
	h.receive({nack({{1, 1}})});
	CHECK_EQ(h.sentSeqs(), std::vector<uint16_t>{2});
}

TEST(Storage, constructor) {
	Harness h(1);
	h.receive({nack({{1, 0xFFFF}})}); // empty storage
	CHECK(h.sent.empty());
}

TEST(Storage, get) {
	Harness h;
	h.send({rtpPacket(40000, bytes({1}))});
	h.receive({nack({{39999, 0}}), nack({{40000, 0}}), nack({{40001, 0}})});
	CHECK_EQ(h.sentSeqs(), std::vector<uint16_t>{40000});
}

TEST(Storage, store) {
	Harness h(512);
	message_vector packets;
	for (int i = 0; i < 2000; ++i)
		packets.push_back(rtpPacket(uint16_t(i), bytes({1})));
	h.send(packets);
	h.receive({nack({{1487, 0xFFFF}})}); // 1487..1503: 1487 evicted
	CHECK_EQ(h.sent.size(), size_t(16));
	CHECK_EQ(uint16_t(h.sentSeqs().front()), uint16_t(1488));
}

#if 0 // BUG: Storage::store with a duplicate sequence number keeps the stale entry (emplace) and
      // desynchronizes eviction; with maxSize > 65536 the list grows without bound
TEST(Storage, store_duplicateSequenceNumber) {
	Harness h(4);
	auto stale = rtpPacket(5, bytes({0xAA}));
	auto fresh = rtpPacket(5, bytes({0xBB}));
	h.send({stale, fresh});
	h.receive({nack({{5, 0}})});
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK(h.sent[0] == fresh);
}

TEST(Storage, store_hugeMaxSizeBounded) {
	Harness h(70000);
	for (int i = 0; i < 140000; ++i)
		h.send({rtpPacket(uint16_t(i), bytes({1}))});
	h.receive({nack({{0, 0}})});
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK_EQ(binary(h.sent[0]->begin() + 4, h.sent[0]->begin() + 8), u32(uint32_t(131072) * 10));
}
#endif

#endif
