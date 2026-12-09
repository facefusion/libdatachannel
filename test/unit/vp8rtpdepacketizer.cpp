/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/vp8rtpdepacketizer.hpp"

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

const message_callback noSend = [](message_ptr) {};

message_vector run(message_vector messages) {
	shared_ptr<MediaHandler> handler = std::make_shared<VP8RtpDepacketizer>();
	handler->incoming(messages, noSend);
	return messages;
}

// Descriptor bytes
const int S = 0x10, X = 0x80;
const int I = 0x80, L = 0x40, T = 0x20, K = 0x10;

} // namespace

TEST(VP8RtpDepacketizer, constructor) {
	auto depacketizer = std::make_shared<VP8RtpDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	CHECK(handler->next() == nullptr);
}

TEST(VP8RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<VP8RtpDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(1, 0, false, bytes({S, 1}))};
	handler->incoming(messages, noSend);
	std::weak_ptr<VP8RtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	handler.reset();
	CHECK(weak.expired());
}

TEST(VP8RtpDepacketizer, reassemble) {
	auto out = run({rtpPacket(1, 3000, true, bytes({S, 0xAA, 0xBB}), 100)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({0xAA, 0xBB}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(3000));
	CHECK_EQ(out[0]->frameInfo->payloadType, uint8_t(100));
}

TEST(VP8RtpDepacketizer, reassemble_multiplePackets) {
	auto out =
	    run({rtpPacket(10, 0, false, bytes({S, 1, 2})), rtpPacket(11, 0, false, bytes({0, 3})),
		     rtpPacket(12, 0, true, bytes({0, 4, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3, 4, 5}));
}

TEST(VP8RtpDepacketizer, reassemble_multiplePartitions) {
	auto out =
	    run({rtpPacket(1, 0, false, bytes({S, 1})), rtpPacket(2, 0, false, bytes({0, 2})),
		     rtpPacket(3, 0, false, bytes({S | 1, 3})), rtpPacket(4, 0, true, bytes({1, 4}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3, 4}));
}

TEST(VP8RtpDepacketizer, reassemble_sequenceWraparound) {
	auto out = run({rtpPacket(65535, 0, false, bytes({S, 1})),
	                rtpPacket(0, 0, false, bytes({0, 2})), rtpPacket(1, 0, true, bytes({0, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3}));
}

TEST(VP8RtpDepacketizer, reassemble_lossDropsFrame) {
	auto out = run({rtpPacket(1, 0, false, bytes({S, 1})), rtpPacket(3, 0, true, bytes({0, 3}))});
	CHECK(out.empty());
}

TEST(VP8RtpDepacketizer, reassemble_lossKeepsLaterPartition) {
	// First partition is incomplete, second one is complete
	auto out =
	    run({rtpPacket(1, 0, false, bytes({S, 1})), rtpPacket(3, 0, false, bytes({0, 3})),
		     rtpPacket(4, 0, false, bytes({S | 1, 4})), rtpPacket(5, 0, true, bytes({1, 5}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({4, 5}));
}

TEST(VP8RtpDepacketizer, reassemble_duplicates) {
	auto out = run({rtpPacket(1, 0, false, bytes({S, 1})), rtpPacket(1, 0, false, bytes({S, 1})),
	                rtpPacket(2, 0, true, bytes({0, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2}));
}

TEST(VP8RtpDepacketizer, reassemble_framesNotGlued) {
	auto out =
	    run({rtpPacket(1, 100, false, bytes({S, 1})), rtpPacket(2, 100, false, bytes({0, 2})),
		     rtpPacket(3, 200, true, bytes({S, 3}))});
	// The first frame lacks its marker and is not recoverable, the second one is complete
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({3}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(200));
}

TEST(VP8RtpDepacketizer, reassemble_extendedDescriptor) {
	// X with I (15-bit PictureID), L, T and K
	auto out =
	    run({rtpPacket(1, 0, true, bytes({X | S, I | L | T | K, 0x80, 0x01, 0x05, 0x40, 9}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({9}));

	// X with I (7-bit PictureID) only
	out = run({rtpPacket(1, 0, true, bytes({X | S, I, 0x7F, 8}))});
	CHECK_EQ(binary(*out[0]), bytes({8}));

	// X with only K
	out = run({rtpPacket(1, 0, true, bytes({X | S, K, 0x01, 7}))});
	CHECK_EQ(binary(*out[0]), bytes({7}));
}

TEST(VP8RtpDepacketizer, reassemble_truncatedDescriptors) {
	// Every truncation point of the descriptor is rejected without reading past the payload
	const binary full = bytes({X | S, I | L | T | K, 0x80, 0x01, 0x05, 0x40});
	for (size_t n = 1; n < full.size(); ++n) {
		binary truncated(full.begin(), full.begin() + n);
		auto out = run({rtpPacket(1, 0, true, truncated)});
		CHECK(out.empty());
	}
	// Descriptor only, no data: an empty frame is not output
	CHECK(run({rtpPacket(1, 0, true, full)}).empty());
}

TEST(VP8RtpDepacketizer, reassemble_paddingAndEmpty) {
	auto padded = rtpPacket(1, 0, true, bytes({S, 1, 2, 0, 2}));
	(*padded)[0] = byte(0xA0);
	auto out = run({padded});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2}));

	auto overPadded = rtpPacket(1, 0, true, bytes({S, 1, 0x40}));
	(*overPadded)[0] = byte(0xA0);
	CHECK(run({overPadded}).empty());
	CHECK(run({rtpPacket(1, 0, true, {})}).empty());
}

TEST(VP8RtpDepacketizer, reassemble_extensionOverflow) {
	auto packet = rtpPacket(1, 0, true, bytes({0xBE, 0xDE, 0x00, 0x40, S, 1}));
	(*packet)[0] = byte(0x90);
	CHECK(run({packet}).empty());
}

#endif
