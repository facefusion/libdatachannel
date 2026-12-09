/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/vp9rtpdepacketizer.hpp"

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

const message_callback noSend = [](message_ptr) {};

message_vector run(message_vector messages) {
	shared_ptr<MediaHandler> handler = std::make_shared<VP9RtpDepacketizer>();
	handler->incoming(messages, noSend);
	return messages;
}

binary single(const binary &payload) {
	auto out = run({rtpPacket(1, 0, true, payload)});
	return out.empty() ? binary{} : binary(*out[0]);
}

// First descriptor byte
const int I = 0x80, P = 0x40, L = 0x20, F = 0x10, B = 0x08, E = 0x04, V = 0x02;

} // namespace

TEST(VP9RtpDepacketizer, constructor) {
	shared_ptr<MediaHandler> handler = std::make_shared<VP9RtpDepacketizer>();
	CHECK(handler->last() == handler);
}

TEST(VP9RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<VP9RtpDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(1, 0, false, bytes({B, 1}))};
	handler->incoming(messages, noSend);
	std::weak_ptr<VP9RtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	handler.reset();
	CHECK(weak.expired());
}

TEST(VP9RtpDepacketizer, reassemble) {
	auto out = run({rtpPacket(9, 1800, true, bytes({B | E, 0xAA, 0xBB}), 98)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({0xAA, 0xBB}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(1800));
	CHECK_EQ(out[0]->frameInfo->payloadType, uint8_t(98));
}

TEST(VP9RtpDepacketizer, reassemble_multiplePackets) {
	auto out =
	    run({rtpPacket(65534, 0, false, bytes({B, 1, 2})),
		     rtpPacket(65535, 0, false, bytes({0, 3})), rtpPacket(0, 0, true, bytes({E, 4}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3, 4}));
}

TEST(VP9RtpDepacketizer, reassemble_lossDropsFrame) {
	auto out = run({rtpPacket(1, 0, false, bytes({B, 1})), rtpPacket(2, 0, false, bytes({0, 2})),
	                rtpPacket(4, 0, true, bytes({E, 4}))});
	CHECK(out.empty());
}

TEST(VP9RtpDepacketizer, reassemble_duplicatesAndReorder) {
	auto out = run({rtpPacket(2, 0, false, bytes({0, 2})), rtpPacket(1, 0, false, bytes({B, 1})),
	                rtpPacket(2, 0, false, bytes({0, 2})), rtpPacket(3, 0, true, bytes({E, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3}));
}

TEST(VP9RtpDepacketizer, reassemble_spatialLayers) {
	// Two spatial layers, each starting with B, in one picture
	auto out = run({rtpPacket(1, 0, false, bytes({B | E, 1})),
	                rtpPacket(2, 0, false, bytes({B, 2})), rtpPacket(3, 0, true, bytes({E, 3}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({1, 2, 3}));
}

TEST(VP9RtpDepacketizer, reassemble_framesNotGlued) {
	auto out =
	    run({rtpPacket(1, 100, false, bytes({B, 1})), rtpPacket(2, 200, true, bytes({B | E, 2}))});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(binary(*out[0]), bytes({2}));
	CHECK_EQ(out[0]->frameInfo->timestamp, uint32_t(200));
}

TEST(VP9RtpDepacketizer, reassemble_pictureId) {
	CHECK_EQ(single(bytes({I | B | E, 0x7F, 9})), bytes({9}));       // 7-bit
	CHECK_EQ(single(bytes({I | B | E, 0x81, 0x23, 9})), bytes({9})); // 15-bit
}

TEST(VP9RtpDepacketizer, reassemble_layerIndices) {
	// Non-flexible mode: layer byte + TL0PICIDX
	CHECK_EQ(single(bytes({I | L | B | E, 0x01, 0x20, 0x05, 9})), bytes({9}));
	// Flexible mode: layer byte only
	CHECK_EQ(single(bytes({I | L | F | B | E, 0x01, 0x20, 9})), bytes({9}));
}

TEST(VP9RtpDepacketizer, reassemble_referenceIndices) {
	// Flexible mode with P: up to 3 P_DIFF bytes, N bit chains them
	CHECK_EQ(single(bytes({I | P | F | B | E, 0x01, 0x03, 0x05, 0x06, 9})), bytes({9}));
	CHECK_EQ(single(bytes({I | P | F | B | E, 0x01, 0x02, 9})), bytes({9}));
	// N set on the third reference: the parser stops at 3
	CHECK_EQ(single(bytes({I | P | F | B | E, 0x01, 0x03, 0x03, 0x03, 9})), bytes({9}));
	// P without F: no reference indices
	CHECK_EQ(single(bytes({P | B | E, 9})), bytes({9}));
}

TEST(VP9RtpDepacketizer, reassemble_scalabilityStructure) {
	// N_S = 1 (2 layers), Y, G; 2 picture groups, the first with one reference
	const binary ss = concat(
	    {bytes({(1 << 5) | 0x10 | 0x08}), binary(8, byte(0x11)), bytes({2, 0x04, 0x01, 0x00})});
	CHECK_EQ(single(concat({bytes({B | E | V}), ss, bytes({9, 8})})), bytes({9, 8}));
	// SS without resolution and picture groups
	CHECK_EQ(single(bytes({B | E | V, 0x00, 7})), bytes({7}));
}

TEST(VP9RtpDepacketizer, reassemble_truncatedDescriptors) {
	const binary full = concat({bytes({I | P | L | F | B | E | V, 0x81, 0x23, 0x20, 0x03, 0x02}),
	                            bytes({(1 << 5) | 0x10 | 0x08}), binary(8, byte(0x11)),
	                            bytes({2, 0x08, 0x01, 0x02, 0x00})});
	for (size_t n = 1; n < full.size(); ++n) {
		binary truncated(full.begin(), full.begin() + n);
		auto out = run({rtpPacket(1, 0, true, truncated)});
		CHECK(out.empty());
	}
	CHECK_EQ(single(concat({full, bytes({0x42})})), bytes({0x42}));
}

TEST(VP9RtpDepacketizer, reassemble_hugeScalabilityClaims) {
	// 8 layers with resolution (32 bytes) claimed, 255 picture groups claimed
	CHECK(single(bytes({B | E | V, 0xF0, 1, 2, 3})).empty());
	CHECK(single(bytes({B | E | V, 0x08, 0xFF, 0x0C, 1})).empty());
}

TEST(VP9RtpDepacketizer, reassemble_paddingAndEmpty) {
	auto padded = rtpPacket(1, 0, true, bytes({B | E, 1, 2, 0, 2}));
	(*padded)[0] = byte(0xA0);
	CHECK_EQ(binary(*run({padded})[0]), bytes({1, 2}));

	auto overPadded = rtpPacket(1, 0, true, bytes({B | E, 1, 0x80}));
	(*overPadded)[0] = byte(0xA0);
	CHECK(run({overPadded}).empty());
	CHECK(run({rtpPacket(1, 0, true, {})}).empty());
}

#endif
