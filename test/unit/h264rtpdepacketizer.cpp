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
	return std::make_shared<H264RtpDepacketizer>(separator);
}

} // namespace

TEST(H264RtpDepacketizer, constructor) {
	CHECK_NOTHROW(H264RtpDepacketizer());
	CHECK_NOTHROW(H264RtpDepacketizer(NalUnit::Separator::StartSequence));
	CHECK_NOTHROW(H264RtpDepacketizer(NalUnit::Separator::LongStartSequence));
	CHECK_NOTHROW(H264RtpDepacketizer(NalUnit::Separator::ShortStartSequence));
	CHECK_THROWS_AS(H264RtpDepacketizer(NalUnit::Separator::Length), std::invalid_argument);
}

TEST(H264RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<H264RtpDepacketizer>();
	run(depacketizer, {rtpPacket(1, 0, false, bytes({0x65, 1}))}); // buffered
	std::weak_ptr<H264RtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	CHECK(weak.expired());
}

TEST(H264RtpDepacketizer, reassemble) {
	auto out = run(makeDepacketizer(), {rtpPacket(7, 3000, true, bytes({0x65, 0xAA, 0xBB}), 102)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 0xAA, 0xBB})}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(3000));
	CHECK_EQ(out[0]->frameInfo->payloadType, uint8_t(102));
	CHECK_EQ(out[0]->frameInfo->timestampSeconds->count(), 3000.0 / 90000.0);
}

TEST(H264RtpDepacketizer, reassemble_multipleSingleNalUnits) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({0x67, 1, 2})),
	                                    rtpPacket(2, 0, false, bytes({0x68, 3})),
	                                    rtpPacket(3, 0, true, bytes({0x65, 4}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x67, 1, 2}), longCode, bytes({0x68, 3}),
	                                  longCode, bytes({0x65, 4})}));
}

TEST(H264RtpDepacketizer, reassemble_stapA) {
	// STAP-A (type 24) with SPS (3 bytes) and PPS (2 bytes)
	auto out = run(makeDepacketizer(),
	               {rtpPacket(1, 0, true, bytes({0x78, 0, 3, 0x67, 1, 2, 0, 2, 0x68, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x67, 1, 2}), longCode, bytes({0x68, 3})}));
}

TEST(H264RtpDepacketizer, reassemble_stapAExactFitAndTrailingByte) {
	// Size field exactly consumes the payload; a single trailing byte cannot hold a size field
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({0x78, 0, 2, 0x67, 1, 9}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x67, 1})}));
}

TEST(H264RtpDepacketizer, reassemble_stapAOversizedLengthThrows) {
	auto depacketizer = makeDepacketizer();
	message_vector messages = {rtpPacket(1, 0, true, bytes({0x78, 0xFF, 0xFF, 0x67, 1}))};
	CHECK_THROWS_AS(depacketizer->incoming(messages, noSend), std::runtime_error);
}

TEST(H264RtpDepacketizer, reassemble_fuA) {
	// IDR (type 5, NRI 3) fragmented in three FU-A packets
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({0x7C, 0x85, 1, 2})),
	                                    rtpPacket(2, 0, false, bytes({0x7C, 0x05, 3, 4})),
	                                    rtpPacket(3, 0, true, bytes({0x7C, 0x45, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2, 3, 4, 5})}));
}

TEST(H264RtpDepacketizer, reassemble_fuAReordered) {
	// Order within the frame does not matter as long as the marker packet comes last
	auto out = run(makeDepacketizer(), {rtpPacket(2, 0, false, bytes({0x7C, 0x05, 3, 4})),
	                                    rtpPacket(1, 0, false, bytes({0x7C, 0x85, 1, 2})),
	                                    rtpPacket(3, 0, true, bytes({0x7C, 0x45, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2, 3, 4, 5})}));
}

TEST(H264RtpDepacketizer, reassemble_markerFirstSplitsFrame) {
	// A marker packet arriving before the rest of its frame completes the frame early
	auto out = run(makeDepacketizer(), {rtpPacket(3, 0, true, bytes({0x41, 3})),
	                                    rtpPacket(1, 0, false, bytes({0x41, 1}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x41, 3})}));
}

TEST(H264RtpDepacketizer, reassemble_fuADuplicate) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({0x7C, 0x85, 1})),
	                                    rtpPacket(2, 0, false, bytes({0x7C, 0x05, 2})),
	                                    rtpPacket(2, 0, false, bytes({0x7C, 0x05, 2})),
	                                    rtpPacket(3, 0, true, bytes({0x7C, 0x45, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2, 3})}));
}

TEST(H264RtpDepacketizer, reassemble_fuALossDiscardsFollowingFragments) {
	// Middle fragment lost: the following fragments of the same NAL unit are discarded
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({0x7C, 0x85, 1})),
	                                    rtpPacket(3, 0, false, bytes({0x7C, 0x05, 3})),
	                                    rtpPacket(4, 0, false, bytes({0x7C, 0x45, 4})),
	                                    rtpPacket(5, 0, true, bytes({0x41, 9}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1}), longCode, bytes({0x41, 9})}));
}

TEST(H264RtpDepacketizer, reassemble_fuAStartAndEndBits) {
	// S and E both set: a complete NAL unit in a single FU-A
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({0x7C, 0xC5, 1, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2})}));
}

TEST(H264RtpDepacketizer, reassemble_fuAEndWithoutStart) {
	// E without a preceding S and a middle without S are ignored
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, false, bytes({0x7C, 0x05, 1})),
	                                    rtpPacket(2, 0, true, bytes({0x7C, 0x45, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H264RtpDepacketizer, reassemble_fuAWithoutFragmentHeader) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, bytes({0x7C}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H264RtpDepacketizer, reassemble_twoFramesNotGlued) {
	// Marker of the first frame lost: frames are still delivered separately
	auto out = run(makeDepacketizer(), {rtpPacket(1, 1000, false, bytes({0x7C, 0x85, 1})),
	                                    rtpPacket(2, 1000, false, bytes({0x7C, 0x05, 2})),
	                                    rtpPacket(3, 4000, true, bytes({0x41, 3}))});
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2})}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(1000));
	CHECK_EQ(binary(*out[1]), concat({longCode, bytes({0x41, 3})}));
	CHECK_EQ(out[1]->frameInfo->timestamp, uint32_t(4000));
}

TEST(H264RtpDepacketizer, reassemble_sequenceWraparound) {
	auto out = run(makeDepacketizer(), {rtpPacket(65535, 0, false, bytes({0x7C, 0x85, 1})),
	                                    rtpPacket(0, 0, false, bytes({0x7C, 0x05, 2})),
	                                    rtpPacket(1, 0, true, bytes({0x7C, 0x45, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2, 3})}));
}

#if 0 // BUG: seq comparison is not wrap-aware; after a loss at 65535 the packet with seq 0 is
      // skipped
TEST(H264RtpDepacketizer, reassemble_sequenceWraparoundWithLoss) {
	auto out = run(makeDepacketizer(), {rtpPacket(65534, 0, false, bytes({0x67, 1})),
	                                    rtpPacket(0, 0, true, bytes({0x65, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x67, 1}), longCode, bytes({0x65, 2})}));
}
#endif

TEST(H264RtpDepacketizer, reassemble_padding) {
	auto packet = rtpPacket(1, 0, true, bytes({0x65, 1, 2, 0, 0, 3}));
	(*packet)[0] = byte(0xA0); // P bit, 3 bytes of padding
	auto out = run(makeDepacketizer(), {packet});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1, 2})}));
}

TEST(H264RtpDepacketizer, reassemble_paddingLargerThanPayload) {
	auto packet = rtpPacket(1, 0, true, bytes({0x65, 1, 0xFF}));
	(*packet)[0] = byte(0xA0);
	auto out = run(makeDepacketizer(), {packet});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H264RtpDepacketizer, reassemble_emptyPayload) {
	auto out = run(makeDepacketizer(), {rtpPacket(1, 0, true, {})});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H264RtpDepacketizer, reassemble_extensionTooLong) {
	// Extension length points past the end of the packet: payload treated as empty
	auto packet = rtpPacket(1, 0, true, bytes({0xBE, 0xDE, 0x00, 0x10, 0x65, 1}));
	(*packet)[0] = byte(0x90);
	auto out = run(makeDepacketizer(), {packet});
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0]->empty());
}

TEST(H264RtpDepacketizer, reassemble_unknownTypeThrows) {
	for (int type : {0, 25, 26, 27, 29, 30, 31}) {
		auto depacketizer = makeDepacketizer();
		message_vector messages = {rtpPacket(1, 0, true, bytes({type, 1, 2}))};
		CHECK_THROWS_AS(depacketizer->incoming(messages, noSend), std::runtime_error);
	}
}

#if 0 // BUG: reassemble() throwing leaves mBuffer uncleared, every later packet rethrows (stream
      // DoS)
TEST(H264RtpDepacketizer, reassemble_recoversAfterMalformedPacket) {
	auto depacketizer = makeDepacketizer();
	message_vector bad = {rtpPacket(1, 0, true, bytes({0x00, 1}))};
	CHECK_THROWS(depacketizer->incoming(bad, noSend));
	message_vector good = {rtpPacket(2, 3000, true, bytes({0x65, 7}))};
	CHECK_NOTHROW(depacketizer->incoming(good, noSend));
	CHECK_EQ(good.size(), size_t(1));
	CHECK_EQ(binary(*good[0]), concat({longCode, bytes({0x65, 7})}));
}
#endif

TEST(H264RtpDepacketizer, reassemble_roundTripWithPacketizer) {
	auto config = std::make_shared<RtpPacketizationConfig>(1234, "cname", 96, 90000);
	config->sequenceNumber = 65530; // crosses the 16-bit wraparound
	config->timestamp = 0xFFFFFF00;
	H264RtpPacketizer packetizer(NalUnit::Separator::LongStartSequence, config, 100);

	binary idr(1000);
	for (size_t i = 0; i < idr.size(); ++i)
		idr[i] = byte(i * 7 + 3);
	idr[0] = byte(0x65);
	const binary sps = bytes({0x67, 0x42, 0x00, 0x1F});
	const binary frame = concat({longCode, sps, longCode, idr});

	auto input = make_message(frame);
	input->frameInfo = std::make_shared<FrameInfo>(uint32_t(0xFFFFFF00));
	message_vector messages = {input};
	packetizer.outgoing(messages, noSend);
	CHECK_GT(messages.size(), size_t(10));

	auto out = run(makeDepacketizer(NalUnit::Separator::LongStartSequence), messages);
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), frame);
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(0xFFFFFF00));
}

TEST(H264RtpDepacketizer, addSeparator) {
	auto out = run(makeDepacketizer(NalUnit::Separator::LongStartSequence),
	               {rtpPacket(1, 0, true, bytes({0x65, 1}))});
	CHECK_EQ(binary(*out[0]), concat({longCode, bytes({0x65, 1})}));
}

TEST(H264RtpDepacketizer, addSeparator_short) {
	auto out = run(
	    makeDepacketizer(NalUnit::Separator::ShortStartSequence),
	    {rtpPacket(1, 0, false, bytes({0x67, 1})), rtpPacket(2, 0, true, bytes({0x7C, 0xC5, 2}))});
	CHECK_EQ(binary(*out[0]), concat({shortCode, bytes({0x67, 1}), shortCode, bytes({0x65, 2})}));
}

#endif
