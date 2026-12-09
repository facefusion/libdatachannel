/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Packet loss, reordering and duplication for every codec, end to end over loopback.
//
// The sender chains a LossHandler after its packetizer: it sees the RTP packets of one frame per call and drops,
// reorders or duplicates them following a pattern. The receiver depacketizes and records every frame. Each test
// checks two things:
//   1. no corruption: every delivered frame is byte-identical to the frame sent with that timestamp, at most once;
//   2. no collateral loss: every frame the pattern did not touch is delivered.
// A depacketizer may drop a damaged frame, but must never deliver a broken one or lose an intact one.

#include "media_loopback.hpp"

#include <set>

#if RTC_ENABLE_MEDIA

using namespace media_loopback;

namespace {

enum class Pattern {
	None,               // control
	Random,             // drop 5% of packets at random
	Burst,              // drop 3 consecutive packets across a frame boundary
	FirstPacket,        // drop the first packet of a frame
	MiddlePacket,       // drop a middle packet of a frame
	LastPacket,         // drop the last packet of a frame (the one with the marker bit)
	WholeFrame,         // drop every packet of a frame
	ReorderInFrame,     // swap the first two packets of a frame (neither carries the marker)
	ReorderLastInFrame, // swap the last two packets of a frame (the marker arrives early)
	ReorderFrames,      // deliver a whole frame after the next one
	Duplicate,          // send a packet twice
	WrapLoss,           // drop the packet with sequence number 65535
};

class LossHandler final : public FrameHandler {
public:
	explicit LossHandler(Pattern pattern) : mPattern(pattern) {}

private:
	void onFrame(int index, message_vector &frame, message_vector &result) override {
		const size_t n = frame.size();
		auto drop = [&](size_t i) {
			touch(index);
			frame[i] = nullptr;
		};

		// A held frame (ReorderFrames) goes out after the frame that follows it
		message_vector held;
		held.swap(mHeld);

		// A burst started in the previous frame continues here
		for (size_t i = 0; i < n && mBurstRemaining > 0; ++i, --mBurstRemaining)
			drop(i);

		switch (mPattern) {
		case Pattern::None:
			break;
		case Pattern::Random:
			if (index >= 5 && index < FrameCount - 5)
				for (size_t i = 0; i < n; ++i)
					if (frame[i] && mRandom() % 100 < 5)
						drop(i);
			break;
		case Pattern::Burst:
			if (isTarget(index)) {
				mBurstRemaining = 3;
				for (size_t i = n > 2 ? n - 2 : 0; i < n && mBurstRemaining > 0; ++i, --mBurstRemaining)
					drop(i);
			}
			break;
		case Pattern::FirstPacket:
			if (isTarget(index))
				drop(0);
			break;
		case Pattern::MiddlePacket:
			if (isTarget(index))
				drop(n / 2);
			break;
		case Pattern::LastPacket:
			if (isTarget(index))
				drop(n - 1);
			break;
		case Pattern::WholeFrame:
			if (isTarget(index))
				for (size_t i = 0; i < n; ++i)
					drop(i);
			break;
		case Pattern::ReorderInFrame:
			// Not counted as damage: every packet arrives and the marker still comes last
			if (isTarget(index) && n >= 3)
				std::swap(frame[0], frame[1]);
			break;
		case Pattern::ReorderLastInFrame:
			if (isTarget(index) && n >= 2) {
				std::swap(frame[n - 2], frame[n - 1]);
				touch(index);
			}
			break;
		case Pattern::ReorderFrames:
			if (isTarget(index)) {
				touch(index);
				for (auto &message : frame)
					mHeld.push_back(std::move(message));
				frame.clear();
			}
			break;
		case Pattern::Duplicate:
			// Not counted as damage: SRTP replay protection or the depacketizer must absorb the copy
			if (isTarget(index)) {
				auto copy = make_message(frame[n / 2]->begin(), frame[n / 2]->end());
				frame.insert(frame.begin() + n / 2 + 1, std::move(copy));
			}
			break;
		case Pattern::WrapLoss:
			for (size_t i = 0; i < n; ++i)
				if (frame[i] && header(frame[i])->seqNumber() == 65535)
					drop(i);
			break;
		}

		for (auto &message : frame)
			if (message)
				result.push_back(std::move(message));
		for (auto &message : held)
			result.push_back(std::move(message));
	}

	const Pattern mPattern;
	message_vector mHeld;
	int mBurstRemaining = 0;
	std::mt19937 mRandom{7};
};

void run(Codec codec, Pattern pattern) {
	auto loss = std::make_shared<LossHandler>(pattern);
	// Sequence numbers wrap during the run for WrapLoss, and stay far from the wrap otherwise
	auto result =
	    stream(codec, loss, pattern == Pattern::WrapLoss ? uint16_t(65535 - 20) : uint16_t(1000));

	// 1. No corruption, no duplicates
	std::set<uint32_t> delivered;
	int corrupted = 0;
	int duplicated = 0;
	string firstCorrupted;
	for (const auto &[timestamp, data] : result.received) {
		const size_t index = timestamp / timestampStep(codec);
		const binary *sent = timestamp % timestampStep(codec) == 0 && index < result.sent.size()
		                         ? &result.sent[index]
		                         : nullptr;
		if (!sent || *sent != data)
			if (++corrupted == 1)
				firstCorrupted = describe(codec, timestamp, data, sent);
		if (!delivered.insert(timestamp).second)
			++duplicated;
	}
	if (corrupted > 0)
		FAIL(std::to_string(corrupted) + " corrupted frames, first: " + firstCorrupted);
	CHECK_EQ(duplicated, 0);

	// 2. No collateral loss
	const auto touched = loss->touched();
	int missing = 0;
	for (int i = 0; i < int(result.sent.size()); ++i)
		if (!touched.count(i) && !delivered.count(uint32_t(i) * timestampStep(codec)))
			++missing;
	CHECK_EQ(missing, 0);
}

} // namespace

#define LOSS_TEST(codec, pattern)                                                                  \
	TEST(PacketLoss, codec##_##pattern) { run(Codec::codec, Pattern::pattern); }

LOSS_TEST(VP8, None)
LOSS_TEST(VP8, Random)
LOSS_TEST(VP8, Burst)
LOSS_TEST(VP8, FirstPacket)
LOSS_TEST(VP8, MiddlePacket)
LOSS_TEST(VP8, LastPacket)
LOSS_TEST(VP8, WholeFrame)
LOSS_TEST(VP8, ReorderInFrame)
LOSS_TEST(VP8, ReorderLastInFrame)
LOSS_TEST(VP8, ReorderFrames)
LOSS_TEST(VP8, Duplicate)
LOSS_TEST(VP8, WrapLoss)

LOSS_TEST(VP9, None)
LOSS_TEST(VP9, Random)
LOSS_TEST(VP9, Burst)
LOSS_TEST(VP9, FirstPacket)
LOSS_TEST(VP9, MiddlePacket)
LOSS_TEST(VP9, LastPacket)
LOSS_TEST(VP9, WholeFrame)
LOSS_TEST(VP9, ReorderInFrame)
LOSS_TEST(VP9, ReorderLastInFrame)
LOSS_TEST(VP9, ReorderFrames)
LOSS_TEST(VP9, Duplicate)
LOSS_TEST(VP9, WrapLoss)

LOSS_TEST(AV1, None)
LOSS_TEST(AV1, LastPacket)
LOSS_TEST(AV1, WholeFrame)
LOSS_TEST(AV1, ReorderInFrame)
LOSS_TEST(AV1, ReorderFrames)
LOSS_TEST(AV1, Duplicate)
LOSS_TEST(AV1, WrapLoss)
#if 0 // BUG: AV1RtpDepacketizer ignores sequence gaps and joins OBU fragments across a lost packet (BUGS-VIA-INTEGRATION.md #5)
LOSS_TEST(AV1, Random)
LOSS_TEST(AV1, Burst)
LOSS_TEST(AV1, FirstPacket)
LOSS_TEST(AV1, MiddlePacket)
LOSS_TEST(AV1, ReorderLastInFrame)
#endif

LOSS_TEST(H264, None)
LOSS_TEST(H264, WholeFrame)
LOSS_TEST(H264, ReorderInFrame)
LOSS_TEST(H264, ReorderFrames)
LOSS_TEST(H264, Duplicate)
#if 0 // BUG: H264RtpDepacketizer delivers truncated NAL units after a lost FU-A fragment, empty frames when the first fragment is lost, and a second frame when the marker packet arrives early (BUGS-VIA-INTEGRATION.md #6)
LOSS_TEST(H264, Random)
LOSS_TEST(H264, Burst)
LOSS_TEST(H264, FirstPacket)
LOSS_TEST(H264, MiddlePacket)
LOSS_TEST(H264, LastPacket)
LOSS_TEST(H264, ReorderLastInFrame)
LOSS_TEST(H264, WrapLoss)
#endif

LOSS_TEST(H265, None)
LOSS_TEST(H265, WholeFrame)
LOSS_TEST(H265, ReorderInFrame)
LOSS_TEST(H265, ReorderFrames)
LOSS_TEST(H265, Duplicate)
#if 0 // BUG: H265RtpDepacketizer, same as H264 (BUGS-VIA-INTEGRATION.md #6)
LOSS_TEST(H265, Random)
LOSS_TEST(H265, Burst)
LOSS_TEST(H265, FirstPacket)
LOSS_TEST(H265, MiddlePacket)
LOSS_TEST(H265, LastPacket)
LOSS_TEST(H265, ReorderLastInFrame)
LOSS_TEST(H265, WrapLoss)
#endif

// One packet per audio frame: the in-frame patterns reduce to whole-frame loss
LOSS_TEST(Opus, None)
LOSS_TEST(Opus, Random)
LOSS_TEST(Opus, Burst)
LOSS_TEST(Opus, WholeFrame)
LOSS_TEST(Opus, ReorderFrames)
LOSS_TEST(Opus, Duplicate)
LOSS_TEST(Opus, WrapLoss)

#endif // RTC_ENABLE_MEDIA
