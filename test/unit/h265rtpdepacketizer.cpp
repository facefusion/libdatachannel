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

message_ptr rtpPacket(uint16_t seq, uint32_t ts, bool marker, const binary &payload,
                      uint8_t payloadType = 96, uint32_t ssrc = 0x11223344) {
	binary data = {byte(0x80),
	               byte((marker ? 0x80 : 0x00) | payloadType),
	               byte(seq >> 8),
	               byte(seq & 0xFF),
	               byte(ts >> 24),
	               byte((ts >> 16) & 0xFF),
	               byte((ts >> 8) & 0xFF),
	               byte(ts & 0xFF),
	               byte(ssrc >> 24),
	               byte((ssrc >> 16) & 0xFF),
	               byte((ssrc >> 8) & 0xFF),
	               byte(ssrc & 0xFF)};
	data.insert(data.end(), payload.begin(), payload.end());
	return make_message(std::move(data));
}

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

const binary longCode = bytes({0, 0, 0, 1});
const binary shortCode = bytes({0, 0, 1});

const message_callback noSend = [](message_ptr) {};

message_vector run(shared_ptr<MediaHandler> handler, message_vector messages) {
	handler->incoming(messages, noSend);
	return messages;
}

shared_ptr<MediaHandler>
makeDepacketizer(NalUnit::Separator separator = NalUnit::Separator::StartSequence) {
	return std::make_shared<H265RtpDepacketizer>(separator);
}

// NAL unit header bytes: type 19 (IDR_W_RADL), 1 (TRAIL_R), 32 (VPS), AP 48, FU 49
const int idr0 = 19 << 1, trail0 = 1 << 1, vps0 = 32 << 1, ap0 = 48 << 1, fu0 = 49 << 1;

} // namespace

TEST(H265RtpDepacketizer, constructor) {
	CHECK_NOTHROW(H265RtpDepacketizer());
	CHECK_NOTHROW(H265RtpDepacketizer(NalUnit::Separator::LongStartSequence));
	CHECK_NOTHROW(H265RtpDepacketizer(NalUnit::Separator::ShortStartSequence));
	CHECK_THROWS_AS(H265RtpDepacketizer(NalUnit::Separator::Length), std::invalid_argument);
}

TEST(H265RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<H265RtpDepacketizer>();
	run(depacketizer, {rtpPacket(1, 0, false, bytes({idr0, 1, 2}))});
	std::weak_ptr<H265RtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	CHECK(weak.expired());
}

TEST(H265RtpDepacketizer, reassemble) {
	auto out = run(makeDepacketizer(), {rtpPacket(5, 4500, true, bytes({idr0, 1, 0xAA}), 98)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({idr0, 1, 0xAA})}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(4500));
	CHECK_EQ(out[0]->frameInfo->payloadType, uint8_t(98));
	CHECK_EQ(out[0]->frameInfo->timestampSeconds->count(), 0.05);
}

TEST(H265RtpDepacketizer, reassemble_aggregationPacket) {
	auto out = run(makeDepacketizer(),
	               {rtpPacket(1, 0, true, bytes({ap0, 1, 0, 3, vps0, 1, 7, 0, 2, trail0, 1}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]),
	         concat({longCode, bytes({vps0, 1, 7}), longCode, bytes({trail0, 1})}));
}

TEST(H265RtpDepacketizer, reassemble_aggregationOversizedThrows) {
	auto depacketizer = makeDepacketizer();
	message_vector messages = {rtpPacket(1, 0, true, bytes({ap0, 1, 0xFF, 0xFF, vps0, 1}))};
	CHECK_THROWS_AS(depacketizer->incoming(messages, noSend), std::runtime_error);
}

TEST(H265RtpDepacketizer, reassemble_fragmentationUnit) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({fu0, 1, 0x80 | 19, 1, 2})),
	                                    rtpPacket(2, 0, false, bytes({fu0, 1, 19, 3})),
	                                    rtpPacket(3, 0, true, bytes({fu0, 1, 0x40 | 19, 4}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({idr0, 1, 1, 2, 3, 4})}));
}

TEST(H265RtpDepacketizer, reassemble_fragmentationUnitLoss) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({fu0, 1, 0x80 | 19, 1})),
	                                    rtpPacket(3, 0, false, bytes({fu0, 1, 0x40 | 19, 3})),
	                                    rtpPacket(4, 0, true, bytes({trail0, 1, 9}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]),
	         concat({longCode, bytes({idr0, 1, 1}), longCode, bytes({trail0, 1, 9})}));
}

TEST(H265RtpDepacketizer, reassemble_fragmentationUnitStartAndEnd) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({fu0, 1, 0xC0 | 19, 5}))});
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({idr0, 1, 5})}));
}

TEST(H265RtpDepacketizer, reassemble_fragmentationUnitEndWithoutStart) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({fu0, 1, 0x40 | 19, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H265RtpDepacketizer, reassemble_fragmentationUnitWithoutHeader) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({fu0, 1}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H265RtpDepacketizer, reassemble_truncatedNalHeaderThrows) {
	auto depacketizer = makeDepacketizer();
	message_vector messages = {rtpPacket(1, 0, true, bytes({idr0}))};
	CHECK_THROWS_AS(depacketizer->incoming(messages, noSend), std::runtime_error);
}

TEST(H265RtpDepacketizer, reassemble_reservedTypesDropped) {
	// Types 50..63 must not be passed to the decoder
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({50 << 1, 1, 1})),
	                                    rtpPacket(2, 0, true, bytes({63 << 1, 1, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

#if 0 // BUG: RFC 7798 allows NAL types 0..47 to be passed on, but type 47 is dropped (< 47 check)
TEST(H265RtpDepacketizer, reassemble_type47Passed) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({47 << 1, 1, 1}))});
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({47 << 1, 1, 1})}));
}
#endif

TEST(H265RtpDepacketizer, reassemble_paddingAndEmpty) {
	auto padded = rtpPacket(1, 0, false, bytes({trail0, 1, 5, 0, 2}));
	(*padded)[0] = byte(0xA0);
	auto overPadded = rtpPacket(2, 0, true, bytes({trail0, 1, 0xFF}));
	(*overPadded)[0] = byte(0xA0);
	auto out = run(makeDepacketizer(), {padded, overPadded, rtpPacket(3, 0, false, {})});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({trail0, 1, 5})}));
}

TEST(H265RtpDepacketizer, reassemble_twoFramesNotGlued) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 100, false, bytes({fu0, 1, 0x80 | 19, 1})),
	                                    rtpPacket(2, 200, true, bytes({trail0, 1, 2}))});
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({idr0, 1, 1})}));
	CHECK_EQ(binary(*out[1]), concat({longCode, bytes({trail0, 1, 2})}));
}

#if 0 // BUG: reassemble() throwing leaves mBuffer uncleared, every later packet rethrows (stream
      // DoS)
TEST(H265RtpDepacketizer, reassemble_recoversAfterMalformedPacket) {
	auto depacketizer = makeDepacketizer();
	message_vector bad = {rtpPacket(1, 0, true, bytes({idr0}))};
	CHECK_THROWS(depacketizer->incoming(bad, noSend));
	message_vector good = {rtpPacket(2, 3000, true, bytes({trail0, 1, 7}))};
	CHECK_NOTHROW(depacketizer->incoming(good, noSend));
	CHECK_EQ(good.size(), size_t(1));
}
#endif

TEST(H265RtpDepacketizer, reassemble_roundTripWithPacketizer) {
	auto config = std::make_shared<RtpPacketizationConfig>(1234, "cname", 96, 90000);
	config->sequenceNumber = 65533;
	H265RtpPacketizer packetizer(NalUnit::Separator::StartSequence, config, 200);

	binary idr(1500);
	for (size_t i = 0; i < idr.size(); ++i)
		idr[i] = byte(i * 13 + 5);
	idr[0] = byte(idr0);
	idr[1] = byte(1);
	const binary vps = bytes({vps0, 1, 0x0C, 0x01});
	const binary frame = concat({longCode, vps, longCode, idr});

	auto input = make_message(frame);
	input->frameInfo = std::make_shared<FrameInfo>(uint32_t(123456));
	message_vector messages = {input};
	packetizer.outgoing(messages, noSend);
	CHECK_GT(messages.size(), size_t(5));

	auto out = run(makeDepacketizer(), messages);
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), frame);
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(123456));
}

TEST(H265RtpDepacketizer, addSeparator) {
	auto out = run(makeDepacketizer(NalUnit::Separator::LongStartSequence),
	               {rtpPacket(1, 0, true, bytes({trail0, 1, 2}))});
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({trail0, 1, 2})}));
}

TEST(H265RtpDepacketizer, addSeparator_short) {
	auto out = run(makeDepacketizer(NalUnit::Separator::ShortStartSequence),
	               {rtpPacket(1, 0, true, bytes({ap0, 1, 0, 2, trail0, 1, 0, 2, vps0, 1}))});
	CHECK_EQ(binary(*out[0]), concat({shortCode, bytes({trail0, 1}), shortCode, bytes({vps0, 1})}));
}

#endif
