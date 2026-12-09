/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/vp8rtpdepacketizer.hpp"
#include "rtc/vp8rtppacketizer.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

binary frameData(size_t size, bool keyframe) {
	binary result(size);
	for (size_t i = 0; i < size; ++i)
		result[i] = byte((i * 11 + 1) & 0xFF);
	if (size > 0)
		result[0] = byte(keyframe ? 0x10 : 0x11); // P bit is the inverse key frame flag
	return result;
}

const message_callback noSend = [](message_ptr) {};

shared_ptr<RtpPacketizationConfig> makeConfig(uint16_t seq = 1000, uint32_t ts = 90000) {
	auto config = std::make_shared<RtpPacketizationConfig>(0x1234, "cname", 100, 90000);
	config->sequenceNumber = seq;
	config->timestamp = ts;
	return config;
}

message_vector packetize(MediaHandler &packetizer, const binary &frame) {
	message_vector messages = {make_message(frame)};
	packetizer.outgoing(messages, noSend);
	return messages;
}

const RtpHeader *header(const message_ptr &m) {
	return reinterpret_cast<const RtpHeader *>(m->data());
}

binary payload(const message_ptr &m) { return binary(m->begin() + header(m)->getSize(), m->end()); }

} // namespace

TEST(VP8RtpPacketizer, constructor) {
	auto config = makeConfig();
	VP8RtpPacketizer packetizer(config);
	CHECK(packetizer.rtpConfig == config);
	CHECK_EQ(VP8RtpPacketizer::ClockRate, uint32_t(90000));
	// Default maximum fragment size keeps a 1000 byte frame in one packet
	auto out = packetize(packetizer, frameData(1000, true));
	CHECK_EQ(out.size(), size_t(1));
}

TEST(VP8RtpPacketizer, fragment) {
	auto config = makeConfig(1000, 1234);
	VP8RtpPacketizer packetizer(config, 100);
	auto frame = frameData(250, true);
	auto out = packetize(packetizer, frame);
	CHECK_EQ(out.size(), size_t(3)); // 99 + 99 + 52

	binary reassembled;
	for (size_t i = 0; i < out.size(); ++i) {
		auto p = payload(out[i]);
		CHECK_LE(p.size(), size_t(100));
		CHECK_EQ(p[0], byte(i == 0 ? 0x10 : 0x00)); // S on first only, N clear for key frame
		CHECK_EQ(bool(header(out[i])->marker()), i == out.size() - 1);
		CHECK_EQ(header(out[i])->seqNumber(), uint16_t(1000 + i));
		CHECK_EQ(header(out[i])->timestamp(), uint32_t(1234));
		CHECK_EQ(header(out[i])->payloadType(), uint8_t(100));
		reassembled.insert(reassembled.end(), p.begin() + 1, p.end());
	}
	CHECK_EQ(reassembled, frame);
}

TEST(VP8RtpPacketizer, fragment_interFrameSetsN) {
	VP8RtpPacketizer packetizer(makeConfig(), 100);
	auto out = packetize(packetizer, frameData(150, false));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(byte(payload(out[0])[0]), byte(0x30)); // N | S
	CHECK_EQ(byte(payload(out[1])[0]), byte(0x20)); // N
}

TEST(VP8RtpPacketizer, fragment_exactFitAndOneByteOver) {
	VP8RtpPacketizer packetizer(makeConfig(), 100);
	CHECK_EQ(packetize(packetizer, frameData(99, true)).size(), size_t(1));
	auto out = packetize(packetizer, frameData(100, true));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(payload(out[0]).size(), size_t(100));
	CHECK_EQ(payload(out[1]).size(), size_t(2));
}

TEST(VP8RtpPacketizer, fragment_tooSmall) {
	VP8RtpPacketizer packetizer(makeConfig(), 100);
	CHECK(packetize(packetizer, binary()).empty());
	CHECK(packetize(packetizer, frameData(2, true)).empty());
	CHECK_EQ(packetize(packetizer, frameData(3, true)).size(), size_t(1));
}

TEST(VP8RtpPacketizer, fragment_maxSizeTooSmall) {
	VP8RtpPacketizer zero(makeConfig(), 0);
	CHECK(packetize(zero, frameData(10, true)).empty());
	VP8RtpPacketizer one(makeConfig(), 1);
	CHECK(packetize(one, frameData(10, true)).empty());
	VP8RtpPacketizer two(makeConfig(), 2);
	CHECK_EQ(packetize(two, frameData(10, true)).size(), size_t(10));
}

TEST(VP8RtpPacketizer, fragment_roundTrip) {
	auto config = makeConfig(65530, 0xFFFFFFFF);
	VP8RtpPacketizer packetizer(config, 200);
	shared_ptr<MediaHandler> depacketizer = std::make_shared<VP8RtpDepacketizer>();
	auto frame = frameData(2000, true);
	auto input = make_message(frame);
	input->frameInfo = std::make_shared<FrameInfo>(uint32_t(0xFFFFFFFF));
	message_vector messages = {input};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(11));
	depacketizer->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), frame);
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(0xFFFFFFFF));
}

#endif
