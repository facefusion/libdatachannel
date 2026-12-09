/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Malformed and hostile RTP for every codec, end to end over loopback.
//
// A handler after the sender's packetizer damages one packet (or the stream) of every fifth frame, the way a broken
// or malicious peer would. The packets are then SRTP-protected as usual, so the receiver authenticates them and
// hands them to its depacketizer. Each test checks that:
//   1. the receiver survives (no crash, no sanitizer report);
//   2. no collateral loss: every frame the handler did not touch is delivered intact, so the stream recovers;
//   3. damage stays contained: a frame that is not byte-identical to a sent frame may only carry the timestamp of a
//      damaged frame. For stream anomalies (marker, timestamp, sequence), where every payload byte is still valid,
//      no frame may be corrupted at all.
// A frame is never delivered twice.

#include "media_loopback.hpp"

#include <set>

#if RTC_ENABLE_MEDIA

using namespace media_loopback;

namespace {

enum class Malform {
	// Header damage on one packet of the frame
	ShortPacket,        // cut to 8 bytes, shorter than an RTP header
	EmptyPayload,       // cut to the header, no payload
	MissingExtension,   // X bit set without an extension header: payload bytes are read as one
	OversizedPadding,   // P bit set with a padding length of 255
	CsrcOverflow,       // CSRC count 15: 60 payload bytes are read as CSRCs
	WrongVersion,       // RTP version 1
	UnknownPayloadType, // payload type 127, not negotiated
	// Payload damage on one packet of the frame
	GarbagePayload, // random payload bytes
	FlipDescriptor, // first payload byte inverted (VP8/VP9 descriptor, NAL or aggregation header)
	ZeroPayload,    // payload bytes all zero
	ExtraMarker,    // marker bit on the first packet too, splitting the frame
	// Stream anomalies: every payload byte stays valid
	NoMarker,           // marker bit cleared: the frame ends only when the next timestamp arrives
	TimestampBackwards, // the frame's timestamp is 1.5 frames earlier than its own
	TimestampReused,    // the frame reuses the previous frame's timestamp
	SequenceJump,       // sequence numbers jump by 20000 from this frame on
};

bool isStreamAnomaly(Malform malform) {
	return malform == Malform::NoMarker || malform == Malform::TimestampBackwards ||
	       malform == Malform::TimestampReused || malform == Malform::SequenceJump;
}

size_t headerSize(const message_ptr &packet) {
	return std::min(packet->size(), header(packet)->getSize() +
	                                    header(packet)->getExtensionHeaderSize(packet->size()));
}

void setMarker(const message_ptr &packet, bool marker) {
	(*packet)[1] = (*packet)[1] & byte(0x7F);
	if (marker)
		(*packet)[1] |= byte(0x80);
}

void addToSequence(const message_ptr &packet, uint16_t offset) {
	const uint16_t sequence = uint16_t(header(packet)->seqNumber() + offset);
	(*packet)[2] = byte(sequence >> 8);
	(*packet)[3] = byte(sequence & 0xFF);
}

void subtractFromTimestamp(const message_ptr &packet, uint32_t offset) {
	const uint32_t timestamp = header(packet)->timestamp() - offset;
	for (int i = 0; i < 4; ++i)
		(*packet)[4 + i] = byte((timestamp >> (24 - 8 * i)) & 0xFF);
}

class MalformHandler final : public FrameHandler {
public:
	MalformHandler(Codec codec, Malform malform) : mCodec(codec), mMalform(malform) {}

private:
	void onFrame(int index, message_vector &frame, message_vector &result) override {
		for (auto &packet : frame)
			if (mSequenceOffset)
				addToSequence(packet, mSequenceOffset);

		if (isTarget(index)) {
			touch(index);
			damage(frame);
		}

		for (auto &packet : frame)
			result.push_back(std::move(packet));
	}

	void damage(message_vector &frame) {
		const auto &packet = frame[frame.size() / 2];
		const size_t payload = headerSize(packet);
		switch (mMalform) {
		case Malform::ShortPacket:
			packet->resize(8);
			break;
		case Malform::EmptyPayload:
			packet->resize(payload);
			break;
		case Malform::MissingExtension:
			(*packet)[0] |= byte(0x10);
			break;
		case Malform::OversizedPadding:
			(*packet)[0] |= byte(0x20);
			packet->back() = byte(255);
			break;
		case Malform::CsrcOverflow:
			(*packet)[0] |= byte(0x0F);
			break;
		case Malform::WrongVersion:
			(*packet)[0] = ((*packet)[0] & byte(0x3F)) | byte(0x40);
			break;
		case Malform::UnknownPayloadType:
			(*packet)[1] = ((*packet)[1] & byte(0x80)) | byte(127);
			break;
		case Malform::GarbagePayload: {
			binary garbage = randomBytes(int(packet->size()), packet->size() - payload);
			std::copy(garbage.begin(), garbage.end(), packet->begin() + payload);
			break;
		}
		case Malform::FlipDescriptor:
			if (packet->size() > payload)
				(*packet)[payload] ^= byte(0xFF);
			break;
		case Malform::ZeroPayload:
			std::fill(packet->begin() + payload, packet->end(), byte(0));
			break;
		case Malform::ExtraMarker:
			setMarker(frame.front(), true);
			break;
		case Malform::NoMarker:
			for (auto &p : frame)
				setMarker(p, false);
			break;
		case Malform::TimestampBackwards:
			for (auto &p : frame)
				subtractFromTimestamp(p, timestampStep(mCodec) * 3 / 2);
			break;
		case Malform::TimestampReused:
			for (auto &p : frame)
				subtractFromTimestamp(p, timestampStep(mCodec));
			break;
		case Malform::SequenceJump:
			if (!mSequenceOffset) {
				mSequenceOffset = 20000;
				for (auto &p : frame)
					addToSequence(p, mSequenceOffset);
			}
			break;
		}
	}

	const Codec mCodec;
	const Malform mMalform;
	uint16_t mSequenceOffset = 0;
};

void run(Codec codec, Malform malform) {
	auto handler = std::make_shared<MalformHandler>(codec, malform);
	auto result = stream(codec, handler, 1000);
	const auto touched = handler->touched();
	const uint32_t step = timestampStep(codec);

	// Match delivered frames by content: stream anomalies change the timestamp of intact frames
	std::map<binary, int> sentIndex;
	for (int i = 0; i < int(result.sent.size()); ++i)
		sentIndex.emplace(result.sent[i], i);

	std::map<int, int> deliveries;
	int corrupted = 0;
	int escaped = 0; // corrupted frames carrying the timestamp of an untouched frame
	string firstCorrupted;
	string firstEscaped;
	for (const auto &[timestamp, data] : result.received) {
		auto it = sentIndex.find(data);
		if (it != sentIndex.end()) {
			++deliveries[it->second];
			continue;
		}
		const size_t index = timestamp / step;
		const binary *sent =
		    timestamp % step == 0 && index < result.sent.size() ? &result.sent[index] : nullptr;
		if (++corrupted == 1)
			firstCorrupted = describe(codec, timestamp, data, sent);
		if (!sent || !touched.count(int(index)))
			if (++escaped == 1)
				firstEscaped = describe(codec, timestamp, data, sent);
	}

	// 2. No collateral loss
	int missing = 0;
	for (int i = 0; i < int(result.sent.size()); ++i)
		if (!touched.count(i) && !deliveries.count(i))
			++missing;
	CHECK_EQ(missing, 0);

	// 3. Damage stays contained
	if (isStreamAnomaly(malform) && corrupted > 0)
		FAIL(std::to_string(corrupted) + " corrupted frames, first: " + firstCorrupted);
	if (escaped > 0)
		FAIL(std::to_string(escaped) + " corrupted frames outside the damaged ones, first: " +
		     firstEscaped);

	int duplicated = 0;
	for (const auto &[index, count] : deliveries)
		if (count > 1)
			++duplicated;
	CHECK_EQ(duplicated, 0);
}

} // namespace

#define MALFORMED_TEST(codec, malform)                                                             \
	TEST(MalformedRtp, codec##_##malform) { run(Codec::codec, Malform::malform); }

#define MALFORMED_TESTS(codec)                                                                     \
	MALFORMED_TEST(codec, ShortPacket)                                                             \
	MALFORMED_TEST(codec, EmptyPayload)                                                            \
	MALFORMED_TEST(codec, MissingExtension)                                                        \
	MALFORMED_TEST(codec, OversizedPadding)                                                        \
	MALFORMED_TEST(codec, CsrcOverflow)                                                            \
	MALFORMED_TEST(codec, WrongVersion)                                                            \
	MALFORMED_TEST(codec, UnknownPayloadType)                                                      \
	MALFORMED_TEST(codec, GarbagePayload)                                                          \
	MALFORMED_TEST(codec, FlipDescriptor)                                                          \
	MALFORMED_TEST(codec, ZeroPayload)                                                             \
	MALFORMED_TEST(codec, ExtraMarker)                                                             \
	MALFORMED_TEST(codec, NoMarker)                                                                \
	MALFORMED_TEST(codec, TimestampBackwards)                                                      \
	MALFORMED_TEST(codec, TimestampReused)                                                         \
	MALFORMED_TEST(codec, SequenceJump)

MALFORMED_TESTS(VP8)
MALFORMED_TESTS(VP9)
MALFORMED_TESTS(AV1)
// H264 except two cases
MALFORMED_TEST(H264, ShortPacket)
MALFORMED_TEST(H264, EmptyPayload)
MALFORMED_TEST(H264, MissingExtension)
MALFORMED_TEST(H264, OversizedPadding)
MALFORMED_TEST(H264, WrongVersion)
MALFORMED_TEST(H264, UnknownPayloadType)
MALFORMED_TEST(H264, GarbagePayload)
MALFORMED_TEST(H264, FlipDescriptor)
MALFORMED_TEST(H264, ExtraMarker)
MALFORMED_TEST(H264, NoMarker)
MALFORMED_TEST(H264, TimestampBackwards)
MALFORMED_TEST(H264, TimestampReused)
MALFORMED_TEST(H264, SequenceJump)
#if 0 // BUG: one packet with NAL type 0 makes reassemble() throw, the buffer is never cleared and the H264 stream
      // stops for good (BUGS-VIA-UNIT-TESTS.md #2, BUGS-VIA-INTEGRATION.md #7)
MALFORMED_TEST(H264, CsrcOverflow)
MALFORMED_TEST(H264, ZeroPayload)
#endif
MALFORMED_TESTS(H265)
MALFORMED_TESTS(Opus)

#endif // RTC_ENABLE_MEDIA
