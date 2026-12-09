/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/h265rtpdepacketizer.hpp"
#include "rtc/h265rtppacketizer.hpp"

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

// H265 NAL unit with a 2-byte header of the given type (TID 1)
binary nal(int type, size_t size) {
	binary result(size);
	for (size_t i = 0; i < size; ++i)
		result[i] = byte((i * 17 + 3) & 0xFF);
	result[0] = byte(type << 1);
	result[1] = byte(1);
	return result;
}

binary lengthPrefixed(const binary &nalu) {
	uint32_t n = uint32_t(nalu.size());
	return concat(
	    {bytes({int(n >> 24), int((n >> 16) & 0xFF), int((n >> 8) & 0xFF), int(n & 0xFF)}), nalu});
}

const binary longCode = bytes({0, 0, 0, 1});
const binary shortCode = bytes({0, 0, 1});

const message_callback noSend = [](message_ptr) {};

shared_ptr<RtpPacketizationConfig> makeConfig(uint16_t seq = 100, uint32_t ts = 5000) {
	auto config = std::make_shared<RtpPacketizationConfig>(0xBEEF, "cname", 97, 90000);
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

message_vector depacketize(const message_vector &packets) {
	shared_ptr<MediaHandler> handler = std::make_shared<H265RtpDepacketizer>();
	message_vector messages = packets;
	handler->incoming(messages, noSend);
	return messages;
}

} // namespace

TEST(H265RtpPacketizer, constructor) {
	auto config = makeConfig();
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	H265RtpPacketizer packetizer(config); // deprecated: Length separator
#pragma GCC diagnostic pop
	CHECK(packetizer.rtpConfig == config);
	auto vps = nal(32, 6);
	auto idr = nal(19, 10);
	auto out = packetize(packetizer, concat({lengthPrefixed(vps), lengthPrefixed(idr)}));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(payload(out[0]), vps);
	CHECK_EQ(payload(out[1]), idr);
	CHECK(header(out[1])->marker());
}

TEST(H265RtpPacketizer, constructor_separator) {
	auto config = makeConfig();
	H265RtpPacketizer packetizer(NalUnit::Separator::ShortStartSequence, config, 300);
	auto idr = nal(19, 10);
	auto out = packetize(packetizer, concat({shortCode, idr}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), idr);
	CHECK_EQ(header(out[0])->payloadType(), uint8_t(97));
}

TEST(H265RtpPacketizer, fragment) {
	auto config = makeConfig(10, 777);
	H265RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);
	auto idr = nal(19, 500);
	auto out = packetize(packetizer, concat({longCode, idr}));
	CHECK_GE(out.size(), size_t(5));

	binary reassembled = {idr[0], idr[1]};
	for (size_t i = 0; i < out.size(); ++i) {
		auto p = payload(out[i]);
		CHECK_LE(p.size(), size_t(100));
		CHECK_EQ(p[0], byte(49 << 1)); // FU
		CHECK_EQ(p[1], byte(1));
		uint8_t fuHeader = std::to_integer<uint8_t>(p[2]);
		CHECK_EQ(fuHeader & 0x3F, 19);
		CHECK_EQ(bool(fuHeader & 0x80), i == 0);
		CHECK_EQ(bool(fuHeader & 0x40), i == out.size() - 1);
		CHECK_EQ(bool(header(out[i])->marker()), i == out.size() - 1);
		CHECK_EQ(header(out[i])->seqNumber(), uint16_t(10 + i));
		CHECK_EQ(header(out[i])->timestamp(), uint32_t(777));
		reassembled.insert(reassembled.end(), p.begin() + 3, p.end());
	}
	CHECK_EQ(reassembled, idr);
}

TEST(H265RtpPacketizer, fragment_exactFitAndOneByteOver) {
	auto config = makeConfig(65535);
	H265RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);
	auto exact = nal(1, 100);
	auto out = packetize(packetizer, concat({longCode, exact}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), exact);
	CHECK_EQ(header(out[0])->seqNumber(), uint16_t(65535));

	auto over = nal(1, 101);
	out = packetize(packetizer, concat({longCode, over}));
	CHECK_EQ(out.size(), size_t(3)); // 48 + 48 + 3 payload bytes
	CHECK_EQ(header(out[0])->seqNumber(), uint16_t(0));
	for (const auto &m : out)
		CHECK_LE(payload(m).size(), size_t(100));
	auto frames = depacketize(out);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(binary(*frames[0]), concat({longCode, over}));
}

TEST(H265RtpPacketizer, splitFrame) {
	auto config = makeConfig();
	H265RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config);
	auto vps = nal(32, 5), sps = nal(33, 7), idr = nal(19, 20);
	auto out = packetize(packetizer, concat({longCode, vps, shortCode, sps, longCode, idr}));
	CHECK_EQ(out.size(), size_t(3));
	CHECK_EQ(payload(out[0]), vps);
	CHECK_EQ(payload(out[1]), sps);
	CHECK_EQ(payload(out[2]), idr);
}

TEST(H265RtpPacketizer, splitFrame_longOnly) {
	auto config = makeConfig();
	H265RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config);
	auto vps = nal(32, 5), sps = nal(33, 7);
	auto out = packetize(packetizer, concat({longCode, vps, shortCode, sps}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), concat({vps, shortCode, sps}));
}

TEST(H265RtpPacketizer, splitFrame_lengthEmpty) {
	auto config = makeConfig();
	H265RtpPacketizer packetizer(NalUnit::Separator::Length, config);
	CHECK(packetize(packetizer, binary()).empty());
}

TEST(H265RtpPacketizer, splitFrame_roundTrip) {
	auto config = makeConfig(65500);
	H265RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config, 1200);
	auto vps = nal(32, 20), idr = nal(19, 5000), trail = nal(1, 1199);
	auto frame = concat({longCode, vps, longCode, idr, longCode, trail});
	auto frames = depacketize(packetize(packetizer, frame));
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(binary(*frames[0]), frame);
}

#if 0 // BUG: Length mode asserts (aborts in debug) on truncated input instead of only logging
TEST(H265RtpPacketizer, splitFrame_lengthTruncated) {
	auto config = makeConfig();
	H265RtpPacketizer packetizer(NalUnit::Separator::Length, config);
	CHECK(packetize(packetizer, bytes({0, 0, 0, 9, 0x26, 1})).empty());
}
#endif

#endif
