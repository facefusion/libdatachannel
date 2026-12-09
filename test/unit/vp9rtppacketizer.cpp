/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/vp9rtpdepacketizer.hpp"
#include "rtc/vp9rtppacketizer.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

// First byte: frame marker 0b10, profile 0, show_existing_frame, frame_type
binary frameData(size_t size, uint8_t firstByte) {
	binary result(size);
	for (size_t i = 0; i < size; ++i)
		result[i] = byte((i * 5 + 2) & 0xFF);
	if (size > 0)
		result[0] = byte(firstByte);
	return result;
}

const uint8_t keyFrame = 0x80, interFrame = 0x84, showExisting = 0x8C;

const message_callback noSend = [](message_ptr) {};

shared_ptr<RtpPacketizationConfig> makeConfig(uint16_t seq = 1, uint32_t ts = 0) {
	auto config = std::make_shared<RtpPacketizationConfig>(0x9999, "cname", 98, 90000);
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

TEST(VP9RtpPacketizer, constructor) {
	auto config = makeConfig();
	VP9RtpPacketizer packetizer(config);
	CHECK(packetizer.rtpConfig == config);
	CHECK_EQ(packetize(packetizer, frameData(1000, keyFrame)).size(), size_t(1));
}

TEST(VP9RtpPacketizer, fragment) {
	auto config = makeConfig(500, 42);
	VP9RtpPacketizer packetizer(config, 100);
	auto frame = frameData(250, keyFrame);
	auto out = packetize(packetizer, frame);
	CHECK_EQ(out.size(), size_t(3));
	CHECK_EQ(byte(payload(out[0])[0]), byte(0x08)); // B
	CHECK_EQ(byte(payload(out[1])[0]), byte(0x00));
	CHECK_EQ(byte(payload(out[2])[0]), byte(0x04)); // E

	binary reassembled;
	for (size_t i = 0; i < out.size(); ++i) {
		CHECK_LE(payload(out[i]).size(), size_t(100));
		CHECK_EQ(bool(header(out[i])->marker()), i == out.size() - 1);
		CHECK_EQ(header(out[i])->seqNumber(), uint16_t(500 + i));
		CHECK_EQ(header(out[i])->timestamp(), uint32_t(42));
		auto p = payload(out[i]);
		reassembled.insert(reassembled.end(), p.begin() + 1, p.end());
	}
	CHECK_EQ(reassembled, frame);
}

TEST(VP9RtpPacketizer, fragment_singlePacketFlags) {
	VP9RtpPacketizer packetizer(makeConfig(), 100);
	auto key = packetize(packetizer, frameData(10, keyFrame));
	CHECK_EQ(byte(payload(key[0])[0]), byte(0x0C)); // B | E
	auto inter = packetize(packetizer, frameData(10, interFrame));
	CHECK_EQ(byte(payload(inter[0])[0]), byte(0x4C)); // P | B | E
	auto existing = packetize(packetizer, frameData(10, showExisting));
	CHECK_EQ(byte(payload(existing[0])[0]), byte(0x0C)); // show_existing_frame is not predicted
}

TEST(VP9RtpPacketizer, fragment_exactFitAndOneByteOver) {
	VP9RtpPacketizer packetizer(makeConfig(), 100);
	CHECK_EQ(packetize(packetizer, frameData(99, keyFrame)).size(), size_t(1));
	auto out = packetize(packetizer, frameData(100, keyFrame));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(payload(out[1]), (binary{byte(0x04), frameData(100, keyFrame)[99]}));
}

TEST(VP9RtpPacketizer, fragment_emptyAndTinyMaxSize) {
	VP9RtpPacketizer packetizer(makeConfig(), 100);
	CHECK(packetize(packetizer, binary()).empty());
	CHECK_EQ(packetize(packetizer, frameData(1, keyFrame)).size(), size_t(1));
	VP9RtpPacketizer one(makeConfig(), 1);
	CHECK(packetize(one, frameData(10, keyFrame)).empty());
	VP9RtpPacketizer two(makeConfig(), 2);
	CHECK_EQ(packetize(two, frameData(5, keyFrame)).size(), size_t(5));
}

TEST(VP9RtpPacketizer, fragment_roundTrip) {
	auto config = makeConfig(65535, 0xFFFFFFFE);
	VP9RtpPacketizer packetizer(config, 300);
	shared_ptr<MediaHandler> depacketizer = std::make_shared<VP9RtpDepacketizer>();
	auto frame = frameData(3000, interFrame);
	auto input = make_message(frame);
	input->frameInfo = std::make_shared<FrameInfo>(uint32_t(0xFFFFFFFE));
	message_vector messages = {input};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(11));
	depacketizer->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), frame);
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(0xFFFFFFFE));
}

#endif
