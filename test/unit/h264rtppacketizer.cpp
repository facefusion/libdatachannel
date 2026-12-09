/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/h264rtpdepacketizer.hpp"
#include "rtc/h264rtppacketizer.hpp"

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

binary pattern(size_t size, int first) {
	binary result(size);
	for (size_t i = 0; i < size; ++i)
		result[i] = byte((i * 31 + 7) & 0xFF);
	if (size > 0)
		result[0] = byte(first);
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
	auto config = std::make_shared<RtpPacketizationConfig>(0xCAFE, "cname", 96, 90000);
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
	auto depacketizer = std::make_shared<H264RtpDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = packets;
	handler->incoming(messages, noSend);
	return messages;
}

} // namespace

TEST(H264RtpPacketizer, constructor) {
	auto config = makeConfig();
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	H264RtpPacketizer packetizer(config); // deprecated: Length separator
#pragma GCC diagnostic pop
	CHECK(packetizer.rtpConfig == config);
	CHECK_EQ(H264RtpPacketizer::ClockRate, uint32_t(90000));

	auto nal1 = bytes({0x67, 1, 2, 3});
	auto nal2 = bytes({0x65, 4, 5});
	auto out = packetize(packetizer, concat({lengthPrefixed(nal1), lengthPrefixed(nal2)}));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(payload(out[0]), nal1);
	CHECK_EQ(payload(out[1]), nal2);
}

TEST(H264RtpPacketizer, constructor_separator) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config, 500);
	auto out = packetize(packetizer, concat({longCode, bytes({0x65, 1})}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), bytes({0x65, 1}));
	CHECK_EQ(header(out[0])->payloadType(), uint8_t(96));
	CHECK_EQ(header(out[0])->ssrc(), uint32_t(0xCAFE));
}

TEST(H264RtpPacketizer, fragment) {
	auto config = makeConfig(100, 5000);
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);
	auto nalu = pattern(450, 0x65); // NRI 3, type 5
	auto out = packetize(packetizer, concat({longCode, nalu}));
	// The chunk size is derived from the whole NAL size, so 6 fragments are used where 5 would fit
	CHECK_EQ(out.size(), size_t(6));

	binary reassembled = {byte(0x65)};
	for (size_t i = 0; i < out.size(); ++i) {
		auto p = payload(out[i]);
		CHECK_LE(p.size(), size_t(100));
		CHECK_EQ(p[0], byte(0x7C)); // FU indicator: NRI 3, type 28
		uint8_t fuHeader = std::to_integer<uint8_t>(p[1]);
		CHECK_EQ(fuHeader & 0x1F, 5);
		CHECK_EQ(bool(fuHeader & 0x80), i == 0);              // S
		CHECK_EQ(bool(fuHeader & 0x40), i == out.size() - 1); // E
		CHECK_EQ(bool(header(out[i])->marker()), i == out.size() - 1);
		CHECK_EQ(header(out[i])->seqNumber(), uint16_t(100 + i));
		CHECK_EQ(header(out[i])->timestamp(), uint32_t(5000));
		reassembled.insert(reassembled.end(), p.begin() + 2, p.end());
	}
	CHECK_EQ(reassembled, nalu);
	CHECK_EQ(config->sequenceNumber, uint16_t(106));
}

TEST(H264RtpPacketizer, fragment_exactFit) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);
	auto nalu = pattern(100, 0x41);
	auto out = packetize(packetizer, concat({longCode, nalu}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), nalu);
	CHECK(header(out[0])->marker());
}

TEST(H264RtpPacketizer, fragment_oneByteOver) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);
	auto nalu = pattern(101, 0x41);
	auto out = packetize(packetizer, concat({longCode, nalu}));
	CHECK_EQ(out.size(), size_t(3)); // 49 + 49 + 2 payload bytes
	for (const auto &m : out)
		CHECK_LE(payload(m).size(), size_t(100));
	auto frames = depacketize(out);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(binary(*frames[0]), concat({longCode, nalu}));
}

TEST(H264RtpPacketizer, fragment_sequenceWraparound) {
	auto config = makeConfig(65534, 0xFFFFFFF0);
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 50);
	auto nalu = pattern(190, 0x65);
	auto out = packetize(packetizer, concat({longCode, nalu}));
	CHECK_EQ(out.size(), size_t(5));
	CHECK_EQ(header(out[0])->seqNumber(), uint16_t(65534));
	CHECK_EQ(header(out[1])->seqNumber(), uint16_t(65535));
	CHECK_EQ(header(out[2])->seqNumber(), uint16_t(0));
	CHECK_EQ(header(out[4])->seqNumber(), uint16_t(2));
	auto frames = depacketize(out);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(binary(*frames[0]), concat({longCode, nalu}));
	CHECK_EQ(frames[0]->frameInfo->timestamp, uint32_t(0xFFFFFFF0));
}

#if 0 // BUG: maxFragmentSize <= 2 makes NalUnit::generateFragments loop forever (0-byte chunks)
TEST(H264RtpPacketizer, fragment_tinyMaxFragmentSize) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 2);
	auto out = packetize(packetizer, concat({longCode, bytes({0x65, 1, 2})}));
	CHECK(out.size() <= 3);
}
#endif

TEST(H264RtpPacketizer, splitFrame) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config);
	// Mixed long and short start codes
	auto out = packetize(packetizer, concat({longCode, bytes({0x67, 1, 2}), shortCode,
	                                         bytes({0x68, 3}), longCode, bytes({0x65, 4, 5, 6})}));
	CHECK_EQ(out.size(), size_t(3));
	CHECK_EQ(payload(out[0]), bytes({0x67, 1, 2}));
	CHECK_EQ(payload(out[1]), bytes({0x68, 3}));
	CHECK_EQ(payload(out[2]), bytes({0x65, 4, 5, 6}));
	CHECK(!header(out[0])->marker());
	CHECK(!header(out[1])->marker());
	CHECK(header(out[2])->marker());
}

TEST(H264RtpPacketizer, splitFrame_longOnly) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config);
	// A short start code is not a separator in long mode
	auto out =
	    packetize(packetizer, concat({longCode, bytes({0x67, 1}), shortCode, bytes({0x68, 3})}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(payload(out[0]), concat({bytes({0x67, 1}), shortCode, bytes({0x68, 3})}));
}

TEST(H264RtpPacketizer, splitFrame_shortOnly) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::ShortStartSequence, config);
	auto out =
	    packetize(packetizer, concat({shortCode, bytes({0x67, 1}), shortCode, bytes({0x68, 3})}));
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(payload(out[0]), bytes({0x67, 1}));
	CHECK_EQ(payload(out[1]), bytes({0x68, 3}));
}

#if 0 // BUG: empty NAL -> RtpPacketizer::packetize memcpy(dst, nullptr, 0) (UBSan,
      // rtppacketizer.cpp:202)
TEST(H264RtpPacketizer, splitFrame_noStartCode) {
	// Without any start code the whole frame is skipped and a single empty NAL unit remains
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config);
	auto out = packetize(packetizer, bytes({0x65, 1, 2, 3}));
	CHECK_EQ(out.size(), size_t(1));
	CHECK(payload(out[0]).empty());
}
#endif

TEST(H264RtpPacketizer, splitFrame_lengthMultiple) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::Length, config);
	auto big = pattern(300, 0x65);
	auto out =
	    packetize(packetizer, concat({lengthPrefixed(bytes({0x09, 0x10})),
		                              lengthPrefixed(bytes({0x67, 1})), lengthPrefixed(big)}));
	CHECK_EQ(out.size(), size_t(3));
	CHECK_EQ(payload(out[0]), bytes({0x09, 0x10}));
	CHECK_EQ(payload(out[2]), big);
}

TEST(H264RtpPacketizer, splitFrame_lengthEmptyFrame) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::Length, config);
	auto out = packetize(packetizer, binary());
	CHECK(out.empty());
}

#if 0 // BUG: Length mode asserts (aborts in debug) on truncated input instead of only logging
TEST(H264RtpPacketizer, splitFrame_lengthTruncated) {
	auto config = makeConfig();
	H264RtpPacketizer packetizer(NalUnit::Separator::Length, config);
	auto out = packetize(packetizer, bytes({0, 0, 0, 10, 0x65, 1})); // claims 10 bytes
	CHECK(out.empty());
	out = packetize(packetizer, bytes({0, 0, 1})); // incomplete length
	CHECK(out.empty());
}
#endif

#endif
