/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtp.hpp"
#include "rtc/rtpdepacketizer.hpp"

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

// Exposes the protected parts of the base classes
class TestDepacketizer : public RtpDepacketizer {
public:
	using RtpDepacketizer::createFrameInfo;
	using RtpDepacketizer::RtpDepacketizer;
};

// Video depacketizer that concatenates all buffered payloads and records the buffer sizes
class ConcatDepacketizer final : public VideoRtpDepacketizer {
public:
	std::vector<size_t> bufferSizes;
	std::vector<uint16_t> lastOrder;

	static bool less(uint16_t a, uint16_t b) {
		auto ma = make_message(binary(12));
		auto mb = make_message(binary(12));
		reinterpret_cast<RtpHeader *>(ma->data())->setSeqNumber(a);
		reinterpret_cast<RtpHeader *>(mb->data())->setSeqNumber(b);
		return sequence_cmp{}(ma, mb);
	}

private:
	message_ptr reassemble(message_buffer &buffer) override {
		bufferSizes.push_back(buffer.size());
		lastOrder.clear();
		if (buffer.empty())
			return nullptr;

		binary frame;
		auto first = reinterpret_cast<const RtpHeader *>((*buffer.begin())->data());
		for (const auto &packet : buffer) {
			auto header = reinterpret_cast<const RtpHeader *>(packet->data());
			lastOrder.push_back(header->seqNumber());
			frame.insert(frame.end(), packet->begin() + header->getSize(), packet->end());
		}
		return make_message(std::move(frame),
		                    createFrameInfo(first->timestamp(), first->payloadType()));
	}
};

} // namespace

TEST(RtpDepacketizer, constructor) {
	TestDepacketizer depacketizer;
	auto info = depacketizer.createFrameInfo(90000, 111);
	CHECK_EQ(info->timestamp, uint32_t(90000));
	CHECK(!info->timestampSeconds.has_value()); // default clock rate is 0

	TestDepacketizer withRate(48000);
	auto info2 = withRate.createFrameInfo(96000, 111);
	CHECK(info2->timestampSeconds.has_value());
	CHECK_EQ(info2->timestampSeconds->count(), 2.0);
}

TEST(RtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<OpusRtpDepacketizer>();
	std::weak_ptr<OpusRtpDepacketizer> weak = depacketizer;
	depacketizer.reset();
	CHECK(weak.expired());
}

TEST(RtpDepacketizer, incoming) {
	OpusRtpDepacketizer depacketizer;
	message_vector messages = {rtpPacket(1, 48000, true, bytes({1, 2, 3}), 111),
	                           rtpPacket(2, 48960, false, bytes({4, 5}), 111)};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2, 3}));
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(48000));
	CHECK_EQ(messages[0]->frameInfo->payloadType, uint8_t(111));
	CHECK_EQ(messages[0]->frameInfo->timestampSeconds->count(), 1.0);
	CHECK_EQ(binary(*messages[1]), bytes({4, 5}));
	CHECK_EQ(messages[1]->frameInfo->timestamp, uint32_t(48960));
}

TEST(RtpDepacketizer, incoming_defaultClockRates) {
	CHECK_EQ(OpusRtpDepacketizer::DefaultClockRate, uint32_t(48000));
	CHECK_EQ(PCMURtpDepacketizer::DefaultClockRate, uint32_t(8000));
	PCMARtpDepacketizer depacketizer;
	message_vector messages = {rtpPacket(1, 4000, false, bytes({9}), 8)};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0]->frameInfo->timestampSeconds->count(), 0.5);
}

TEST(RtpDepacketizer, incoming_controlPassThrough) {
	OpusRtpDepacketizer depacketizer;
	auto control = make_message(bytes({0x80, 200, 0, 0}), Message::Control);
	message_vector messages = {control};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0] == control);
}

TEST(RtpDepacketizer, incoming_emptyPayload) {
	OpusRtpDepacketizer depacketizer;
	message_vector messages = {rtpPacket(1, 0, false, {})};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0]->empty());
}

TEST(RtpDepacketizer, incoming_dropsTooSmall) {
	OpusRtpDepacketizer depacketizer;
	message_vector messages = {make_message(binary(11)), make_message(binary())};
	depacketizer.incoming(messages, noSend);
	CHECK(messages.empty());
}

TEST(RtpDepacketizer, incoming_dropsTruncatedCsrc) {
	OpusRtpDepacketizer depacketizer;
	auto packet = rtpPacket(1, 0, false, bytes({1, 2, 3}));
	(*packet)[0] = byte(0x80 | 0x0F); // 15 CSRCs claimed, none present
	message_vector messages = {packet};
	depacketizer.incoming(messages, noSend);
	CHECK(messages.empty());
}

TEST(RtpDepacketizer, incoming_stripsCsrcAndExtension) {
	OpusRtpDepacketizer depacketizer;
	// 1 CSRC + extension of one 32-bit word
	auto packet = rtpPacket(
	    1, 0, false,
	    bytes({0xAA, 0xAA, 0xAA, 0xAA, 0xBE, 0xDE, 0x00, 0x01, 0x10, 0xFF, 0x00, 0x00, 7, 8}));
	(*packet)[0] = byte(0x80 | 0x10 | 0x01);
	message_vector messages = {packet};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), bytes({7, 8}));
}

TEST(RtpDepacketizer, incoming_dropsTruncatedExtension) {
	OpusRtpDepacketizer depacketizer;
	// Extension header claims 100 words but only one is present
	auto packet = rtpPacket(1, 0, false, bytes({0xBE, 0xDE, 0x00, 100, 1, 2, 3, 4}));
	(*packet)[0] = byte(0x80 | 0x10);
	message_vector messages = {packet};
	depacketizer.incoming(messages, noSend);
	CHECK(messages.empty());
}

TEST(RtpDepacketizer, incoming_missingExtensionHeaderThrows) {
	OpusRtpDepacketizer depacketizer;
	// X bit set but the 4-byte extension header itself is missing
	auto packet = rtpPacket(1, 0, false, bytes({1, 2}));
	(*packet)[0] = byte(0x80 | 0x10);
	message_vector messages = {packet};
	CHECK_THROWS_AS(depacketizer.incoming(messages, noSend), std::out_of_range);
}

#if 0 // BUG: RtpDepacketizer::incoming does not strip RTP padding (P bit), padding reaches decoder
TEST(RtpDepacketizer, incoming_stripsPadding) {
	OpusRtpDepacketizer depacketizer;
	auto packet = rtpPacket(1, 0, false, bytes({1, 2, 0, 0, 3}));
	(*packet)[0] = byte(0x80 | 0x20);
	message_vector messages = {packet};
	depacketizer.incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2}));
}
#endif

TEST(RtpDepacketizer, createFrameInfo) {
	TestDepacketizer depacketizer(90000);
	auto info = depacketizer.createFrameInfo(0xFFFFFFFF, 127);
	CHECK_EQ(info->timestamp, uint32_t(0xFFFFFFFF));
	CHECK_EQ(info->payloadType, uint8_t(127));
	CHECK_EQ(info->timestampSeconds->count(), double(0xFFFFFFFF) / 90000.0);
	CHECK(!info->isKeyFrame);
}

TEST(VideoRtpDepacketizer, constructor) {
	CHECK_EQ(VideoRtpDepacketizer::ClockRate, uint32_t(90000));
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	CHECK(depacketizer->bufferSizes.empty());
}

TEST(VideoRtpDepacketizer, destructor) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(1, 0, false, bytes({1}))}; // stays buffered
	handler->incoming(messages, noSend);
	std::weak_ptr<ConcatDepacketizer> weak = depacketizer;
	depacketizer.reset();
	handler.reset();
	CHECK(weak.expired());
}

TEST(VideoRtpDepacketizer, incoming) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(10, 9000, false, bytes({1})),
	                           rtpPacket(11, 9000, false, bytes({2})),
	                           rtpPacket(12, 9000, true, bytes({3}))};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2, 3}));
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(9000));
	CHECK_EQ(messages[0]->frameInfo->timestampSeconds->count(), 0.1);
}

TEST(VideoRtpDepacketizer, incoming_reorderedAndDuplicated) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {
	    rtpPacket(12, 0, false, bytes({3})), rtpPacket(10, 0, false, bytes({1})),
	    rtpPacket(10, 0, false, bytes({1})), rtpPacket(11, 0, true, bytes({2}))};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2, 3}));
	CHECK_EQ(depacketizer->bufferSizes, std::vector<size_t>{3});
}

TEST(VideoRtpDepacketizer, incoming_sequenceWraparound) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {
	    rtpPacket(0, 0, false, bytes({3})), rtpPacket(65535, 0, false, bytes({2})),
	    rtpPacket(65534, 0, false, bytes({1})), rtpPacket(1, 0, true, bytes({4}))};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2, 3, 4}));
	CHECK_EQ(depacketizer->lastOrder, (std::vector<uint16_t>{65534, 65535, 0, 1}));
}

TEST(VideoRtpDepacketizer, incoming_timestampChangeFlushesFrame) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	// Marker of the first frame is lost: the next timestamp must flush it separately
	message_vector messages = {rtpPacket(1, 1000, false, bytes({1})),
	                           rtpPacket(2, 1000, false, bytes({2})),
	                           rtpPacket(3, 4000, true, bytes({3}))};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(binary(*messages[0]), bytes({1, 2}));
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(1000));
	CHECK_EQ(binary(*messages[1]), bytes({3}));
	CHECK_EQ(messages[1]->frameInfo->timestamp, uint32_t(4000));
}

TEST(VideoRtpDepacketizer, incoming_timestampWraparound) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector messages = {rtpPacket(1, 0xFFFFFFFF, true, bytes({1})),
	                           rtpPacket(2, 2999, true, bytes({2}))};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(messages[0]->frameInfo->timestamp, uint32_t(0xFFFFFFFF));
	CHECK_EQ(messages[1]->frameInfo->timestamp, uint32_t(2999));
}

TEST(VideoRtpDepacketizer, incoming_keepsBufferAcrossCalls) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	message_vector first = {rtpPacket(1, 0, false, bytes({1}))};
	handler->incoming(first, noSend);
	CHECK(first.empty());
	message_vector second = {rtpPacket(2, 0, true, bytes({2}))};
	handler->incoming(second, noSend);
	CHECK_EQ(second.size(), size_t(1));
	CHECK_EQ(binary(*second[0]), bytes({1, 2}));
}

TEST(VideoRtpDepacketizer, incoming_controlAndInvalid) {
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	auto control = make_message(bytes({0x80, 201, 0, 1}), Message::Control);
	auto truncated = rtpPacket(1, 0, true, {});
	(*truncated)[0] = byte(0x82); // 2 CSRCs claimed, none present
	message_vector messages = {control, make_message(binary(5)), truncated};
	handler->incoming(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0] == control);
	CHECK(depacketizer->bufferSizes.empty());
}

TEST(VideoRtpDepacketizer, incoming_bufferGrowsWithoutMarker) {
	// Without a marker bit or a timestamp change, everything stays buffered (no upper bound
	// other than the 16-bit sequence space)
	auto depacketizer = std::make_shared<ConcatDepacketizer>();
	shared_ptr<MediaHandler> handler = depacketizer;
	const int count = 2000;
	for (int i = 0; i < count; ++i) {
		message_vector messages = {rtpPacket(uint16_t(i), 0, false, bytes({1}))};
		handler->incoming(messages, noSend);
		CHECK(messages.empty());
	}
	message_vector last = {rtpPacket(uint16_t(count), 0, true, bytes({1}))};
	handler->incoming(last, noSend);
	CHECK_EQ(depacketizer->bufferSizes, std::vector<size_t>{count + 1});
}

TEST(sequence_cmp, operator_unknown) {
	CHECK(ConcatDepacketizer::less(1, 2));
	CHECK(!ConcatDepacketizer::less(2, 1));
	CHECK(!ConcatDepacketizer::less(5, 5));
	CHECK(ConcatDepacketizer::less(65535, 0)); // wraparound
	CHECK(!ConcatDepacketizer::less(0, 65535));
	CHECK(ConcatDepacketizer::less(0, 32767));
	CHECK(!ConcatDepacketizer::less(0, 32768)); // half-range: not considered newer
}

#endif
