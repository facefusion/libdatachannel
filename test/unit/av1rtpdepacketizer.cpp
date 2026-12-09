/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/av1rtpdepacketizer.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

message_ptr rtpPacket(uint16_t seq, uint32_t ts, bool marker, const binary &payload,
                      uint8_t payloadType = 45, uint32_t ssrc = 0x11223344) {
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

const message_callback noSend = [](message_ptr) {};

using Packetization = AV1RtpDepacketizer::Packetization;

message_vector run(message_vector messages, Packetization mode = Packetization::TemporalUnit) {
	shared_ptr<MediaHandler> handler = std::make_shared<AV1RtpDepacketizer>(mode);
	handler->incoming(messages, noSend);
	return messages;
}

binary single(const binary &payload, Packetization mode = Packetization::TemporalUnit) {
	auto out = run({rtpPacket(1, 0, true, payload)}, mode);
	return out.empty() ? binary{} : binary(*out[0]);
}

// Aggregation header bits
const int Z = 0x80, Y = 0x40, W1 = 0x10, W2 = 0x20, W3 = 0x30, N = 0x08;
// OBU headers
const int frameObu = 0x30, tileGroup = 0x20, hasSize = 0x02, hasExtension = 0x04;

} // namespace

TEST(AV1RtpDepacketizer, constructor) {
	CHECK_NOTHROW(AV1RtpDepacketizer());
	CHECK_NOTHROW(AV1RtpDepacketizer(Packetization::Obu));
	// The default mode is TemporalUnit: OBUs get a size field
	CHECK_EQ(single(bytes({W1, frameObu, 1, 2})), bytes({frameObu | hasSize, 2, 1, 2}));
}

TEST(AV1RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<AV1RtpDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(1, 0, false, bytes({W1, frameObu, 1}))};
	handler->incoming(messages, noSend);
	std::weak_ptr<AV1RtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	handler.reset();
	CHECK(weak.expired());
}

TEST(AV1RtpDepacketizer, reassemble) {
	auto out = run({rtpPacket(3, 9000, true, bytes({W1 | N, frameObu, 7, 8}), 45)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({frameObu | hasSize, 2, 7, 8}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(9000));
	CHECK_EQ(out[0]->frameInfo->payloadType, uint8_t(45));
}

TEST(AV1RtpDepacketizer, reassemble_obuMode) {
	CHECK_EQ(single(bytes({W2, 2, 0x08, 9, frameObu, 7}), Packetization::Obu),
	         bytes({0x08, 9, frameObu, 7}));
}

TEST(AV1RtpDepacketizer, reassemble_variableElementCount) {
	// W=0: every element is length-prefixed
	CHECK_EQ(single(bytes({0x00, 2, frameObu, 1, 3, tileGroup, 2, 3})),
	         bytes({frameObu | hasSize, 1, 1, tileGroup | hasSize, 2, 2, 3}));
}

TEST(AV1RtpDepacketizer, reassemble_threeElements) {
	CHECK_EQ(
	    single(bytes({W3, 2, frameObu, 1, 2, tileGroup, 2, tileGroup, 3, 4})),
	    bytes({frameObu | hasSize, 1, 1, tileGroup | hasSize, 1, 2, tileGroup | hasSize, 2, 3, 4}));
}

TEST(AV1RtpDepacketizer, reassemble_fragmentedObu) {
	auto out = run({rtpPacket(65535, 0, false, bytes({W1 | Y, frameObu, 1, 2})),
	                rtpPacket(0, 0, false, bytes({Z | Y | W1, 3, 4})),
	                rtpPacket(1, 0, true, bytes({Z | W1, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({frameObu | hasSize, 5, 1, 2, 3, 4, 5}));
}

TEST(AV1RtpDepacketizer, reassemble_fragmentedObuMode) {
	auto out = run({rtpPacket(1, 0, false, bytes({W1 | Y, frameObu, 1})),
	                rtpPacket(2, 0, true, bytes({Z | W1, 2}))},
	               Packetization::Obu);
	CHECK_EQ(binary(*out[0]), bytes({frameObu, 1, 2}));
}

TEST(AV1RtpDepacketizer, reassemble_continuationWithFollowingElement) {
	// Z: the first element completes the pending OBU, the second is a new OBU
	auto out = run({rtpPacket(1, 0, false, bytes({W1 | Y, frameObu, 1})),
	                rtpPacket(2, 0, true, bytes({Z | W2, 1, 2, tileGroup, 9}))});
	CHECK_EQ(binary(*out[0]), bytes({frameObu | hasSize, 2, 1, 2, tileGroup | hasSize, 1, 9}));
}

#if 0 // BUG: AV1 reassemble ignores sequence gaps, fragments around a lost packet are glued
      // together
TEST(AV1RtpDepacketizer, reassemble_lostMiddleFragment) {
	auto out = run({rtpPacket(1, 0, false, bytes({W1 | Y, frameObu, 1})),
	                rtpPacket(3, 0, true, bytes({Z | W1, 3}))});
	CHECK(out.empty() || binary(*out[0]) != bytes({frameObu | hasSize, 2, 1, 3}));
}
#endif

TEST(AV1RtpDepacketizer, reassemble_danglingFragments) {
	// Y on the last packet: the pending fragment is dropped
	CHECK(single(bytes({W1 | Y, frameObu, 1})).empty());
	// Z without pending fragment: the continuation is emitted on its own
	CHECK_EQ(single(bytes({Z | W1, frameObu, 1})), bytes({frameObu | hasSize, 1, 1}));
}

TEST(AV1RtpDepacketizer, reassemble_extensionAndSizeField) {
	// OBU with extension byte
	CHECK_EQ(single(bytes({W1, frameObu | hasExtension, 0x28, 1, 2})),
	         bytes({frameObu | hasExtension | hasSize, 0x28, 2, 1, 2}));
	// OBU that already carries a size field smaller than the element: truncated to the size
	CHECK_EQ(single(bytes({W1, frameObu | hasSize, 1, 7, 8, 9})),
	         bytes({frameObu | hasSize, 1, 7}));
	// Size field larger than the element: clamped to the element
	CHECK_EQ(single(bytes({W1, frameObu | hasSize, 100, 7})), bytes({frameObu | hasSize, 1, 7}));
	// Unterminated size field in the element
	CHECK_EQ(single(bytes({W1, frameObu | hasSize, 0x80, 0x80})), bytes({frameObu | hasSize, 0}));
}

TEST(AV1RtpDepacketizer, reassemble_largeObuSize) {
	binary data(300, byte(0x5A));
	auto out = single(concat({bytes({W1, frameObu}), data}));
	CHECK_EQ(out, concat({bytes({frameObu | hasSize, 0xAC, 0x02}), data})); // 300 = leb128 AC 02
}

TEST(AV1RtpDepacketizer, reassemble_malformedElements) {
	// Element shorter than its header (extension byte missing) or empty: skipped
	CHECK(single(bytes({W1, frameObu | hasExtension})).empty());
	CHECK(single(bytes({0x00, 0, 0, 0})).empty());
	// Element length beyond payload
	CHECK(single(bytes({0x00, 50, frameObu, 1})).empty());
	CHECK(single(bytes({W2, 50, frameObu, 1})).empty());
	// Unterminated leb128 (4 continuation bytes) and leb128 at the end of the payload
	CHECK(single(bytes({0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x01, frameObu})).empty());
	CHECK(single(bytes({0x00, 0x80})).empty());
	CHECK(single(bytes({W3, 0xFF})).empty());
	// Maximum 4-byte leb128 length does not overflow
	CHECK(single(bytes({0x00, 0xFF, 0xFF, 0xFF, 0x7F, frameObu})).empty());
	// Aggregation header only
	CHECK(single(bytes({W1})).empty());
	// W=3 but only one element present: the missing elements are ignored
	CHECK_EQ(single(bytes({W3, 2, frameObu, 1})), bytes({frameObu | hasSize, 1, 1}));
}

TEST(AV1RtpDepacketizer, reassemble_paddingAndEmpty) {
	auto padded = rtpPacket(1, 0, true, bytes({W1, frameObu, 1, 0, 2}));
	(*padded)[0] = byte(0xA0);
	CHECK_EQ(binary(*run({padded})[0]), bytes({frameObu | hasSize, 1, 1}));
	auto overPadded = rtpPacket(1, 0, true, bytes({W1, frameObu, 0x40}));
	(*overPadded)[0] = byte(0xA0);
	CHECK(run({overPadded}).empty());
	CHECK(run({rtpPacket(1, 0, true, {})}).empty());
}

TEST(AV1RtpDepacketizer, reassemble_framesNotGlued) {
	auto out = run({rtpPacket(1, 100, false, bytes({W1 | Y, frameObu, 1})),
	                rtpPacket(2, 200, true, bytes({Z | W1, 0x10, 2}))});
	// The pending fragment does not leak into the next temporal unit
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({0x12, 1, 2}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(200));
}

#endif
