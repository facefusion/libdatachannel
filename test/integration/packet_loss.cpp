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

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include <chrono>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std::chrono_literals;

namespace {

enum class Codec { VP8, VP9, AV1, H264, H265, Opus };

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

const SSRC Ssrc = 4242;
const int FrameCount = 50;
const size_t VideoFrameSize = 3500; // 3 or more packets at the default 1200-byte fragment size
const size_t AudioFrameSize = 120;

bool isAudio(Codec codec) { return codec == Codec::Opus; }

uint32_t timestampStep(Codec codec) { return isAudio(codec) ? 960 : 3000; }

// Frames the pattern touches: only frames 5 to 44, every fifth, so that clean frames surround each damaged one
bool isTarget(int frame) { return frame >= 5 && frame < FrameCount - 5 && frame % 5 == 0; }

// Random payload without zero bytes, so H264/H265 frames hold exactly one NAL unit
binary randomBytes(int seed, size_t size) {
	std::mt19937 rng(seed);
	std::uniform_int_distribution<int> dist(1, 255);
	binary data(size);
	for (auto &b : data)
		b = byte(dist(rng));
	return data;
}

binary makeFrame(Codec codec, int index) {
	if (isAudio(codec))
		return randomBytes(index, AudioFrameSize);

	binary payload = randomBytes(index, VideoFrameSize);
	binary frame;
	switch (codec) {
	case Codec::H264:
		frame = {byte(0), byte(0), byte(0), byte(1), byte(0x65)}; // IDR slice
		break;
	case Codec::H265:
		frame = {byte(0), byte(0), byte(0), byte(1), byte(0x02), byte(0x01)}; // TRAIL_R
		break;
	case Codec::AV1: {
		// One OBU_FRAME with a size field, as a temporal unit
		frame.push_back(byte(0x32));
		size_t length = payload.size();
		do {
			byte b = byte(length & 0x7F);
			length >>= 7;
			frame.push_back(length ? (b | byte(0x80)) : b);
		} while (length);
		break;
	}
	default:
		break;
	}
	frame.insert(frame.end(), payload.begin(), payload.end());
	return frame;
}

Description::Media makeDescription(Codec codec) {
	if (isAudio(codec)) {
		Description::Audio audio("audio", Description::Direction::SendRecv);
		audio.addOpusCodec(111);
		audio.addSSRC(Ssrc, "loss");
		return audio;
	}
	Description::Video video("video", Description::Direction::SendRecv);
	switch (codec) {
	case Codec::VP8:
		video.addVP8Codec(96);
		break;
	case Codec::VP9:
		video.addVP9Codec(96);
		break;
	case Codec::AV1:
		video.addAV1Codec(96);
		break;
	case Codec::H264:
		video.addH264Codec(96);
		break;
	case Codec::H265:
		video.addH265Codec(96);
		break;
	default:
		break;
	}
	video.addSSRC(Ssrc, "loss");
	return video;
}

shared_ptr<MediaHandler> makePacketizer(Codec codec, shared_ptr<RtpPacketizationConfig> config) {
	switch (codec) {
	case Codec::VP8:
		return std::make_shared<VP8RtpPacketizer>(config);
	case Codec::VP9:
		return std::make_shared<VP9RtpPacketizer>(config);
	case Codec::AV1:
		return std::make_shared<AV1RtpPacketizer>(AV1RtpPacketizer::Packetization::TemporalUnit,
		                                          config);
	case Codec::H264:
		return std::make_shared<H264RtpPacketizer>(H264RtpPacketizer::Separator::LongStartSequence,
		                                           config);
	case Codec::H265:
		return std::make_shared<H265RtpPacketizer>(H265RtpPacketizer::Separator::LongStartSequence,
		                                           config);
	case Codec::Opus:
		return std::make_shared<OpusRtpPacketizer>(config);
	}
	return nullptr;
}

shared_ptr<MediaHandler> makeDepacketizer(Codec codec) {
	switch (codec) {
	case Codec::VP8:
		return std::make_shared<VP8RtpDepacketizer>();
	case Codec::VP9:
		return std::make_shared<VP9RtpDepacketizer>();
	case Codec::AV1:
		return std::make_shared<AV1RtpDepacketizer>(AV1RtpDepacketizer::Packetization::TemporalUnit);
	case Codec::H264:
		return std::make_shared<H264RtpDepacketizer>(
		    H264RtpDepacketizer::Separator::LongStartSequence);
	case Codec::H265:
		return std::make_shared<H265RtpDepacketizer>(
		    H265RtpDepacketizer::Separator::LongStartSequence);
	case Codec::Opus:
		return std::make_shared<OpusRtpDepacketizer>();
	}
	return nullptr;
}

const RtpHeader *header(const message_ptr &message) {
	return reinterpret_cast<const RtpHeader *>(message->data());
}

// Applies a pattern to outgoing RTP: each outgoing() call carries the packets of one frame
class LossHandler final : public MediaHandler {
public:
	explicit LossHandler(Pattern pattern) : mPattern(pattern) {}

	void outgoing(message_vector &messages, [[maybe_unused]] const message_callback &send) override {
		message_vector result;
		for (auto &message : messages) {
			if (message->type == Message::Control || message->size() < sizeof(RtpHeader))
				result.push_back(std::move(message)); // RTCP and anything else pass untouched
			else
				mFrame.push_back(std::move(message));
		}
		if (!mFrame.empty())
			apply(result);
		mFrame.clear();
		messages.swap(result);
	}

	std::set<uint32_t> affected() const {
		std::lock_guard lock(mMutex);
		return mAffected;
	}

private:
	void touch(uint32_t timestamp) {
		std::lock_guard lock(mMutex);
		mAffected.insert(timestamp);
	}

	void drop(size_t i) {
		touch(header(mFrame[i])->timestamp());
		mFrame[i] = nullptr;
	}

	void apply(message_vector &result) {
		const int index = mIndex++;
		const size_t n = mFrame.size();
		const uint32_t timestamp = header(mFrame[0])->timestamp();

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
					if (mFrame[i] && mRandom() % 100 < 5)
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
				std::swap(mFrame[0], mFrame[1]);
			break;
		case Pattern::ReorderLastInFrame:
			if (isTarget(index) && n >= 2) {
				std::swap(mFrame[n - 2], mFrame[n - 1]);
				touch(timestamp);
			}
			break;
		case Pattern::ReorderFrames:
			if (isTarget(index)) {
				touch(timestamp);
				for (auto &message : mFrame)
					mHeld.push_back(std::move(message));
				mFrame.clear();
			}
			break;
		case Pattern::Duplicate:
			// Not counted as damage: SRTP replay protection or the depacketizer must absorb the copy
			if (isTarget(index)) {
				auto copy = make_message(mFrame[n / 2]->begin(), mFrame[n / 2]->end());
				mFrame.insert(mFrame.begin() + n / 2 + 1, std::move(copy));
			}
			break;
		case Pattern::WrapLoss:
			for (size_t i = 0; i < n; ++i)
				if (mFrame[i] && header(mFrame[i])->seqNumber() == 65535)
					drop(i);
			break;
		}

		for (auto &message : mFrame)
			if (message)
				result.push_back(std::move(message));
		for (auto &message : held)
			result.push_back(std::move(message));
	}

	const Pattern mPattern;
	message_vector mFrame;
	message_vector mHeld;
	int mIndex = 0;
	int mBurstRemaining = 0;
	std::mt19937 mRandom{7};
	mutable std::mutex mMutex;
	std::set<uint32_t> mAffected;
};

template <typename Predicate> bool waitFor(Predicate predicate, std::chrono::milliseconds timeout) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(5ms);
	}
	return true;
}

void link(shared_ptr<PeerConnection> from, shared_ptr<PeerConnection> to) {
	weak_ptr<PeerConnection> weakTo = to;
	from->onLocalDescription([weakTo](Description description) {
		if (auto pc = weakTo.lock())
			pc->setRemoteDescription(std::move(description));
	});
	from->onLocalCandidate([weakTo](Candidate candidate) {
		if (auto pc = weakTo.lock())
			pc->addRemoteCandidate(std::move(candidate));
	});
}

void run(Codec codec, Pattern pattern) {
	Configuration config;
	config.bindAddress = "127.0.0.1";
	auto sender = std::make_shared<PeerConnection>(config);
	auto receiver = std::make_shared<PeerConnection>(config);
	link(sender, receiver);
	link(receiver, sender);

	std::mutex mutex;
	shared_ptr<Track> remote;
	std::vector<std::pair<uint32_t, binary>> received;
	receiver->onTrack([&](shared_ptr<Track> track) {
		track->setMediaHandler(makeDepacketizer(codec));
		track->onFrame([&](binary data, FrameInfo info) {
			std::lock_guard lock(mutex);
			received.emplace_back(info.timestamp, std::move(data));
		});
		std::lock_guard lock(mutex);
		remote = std::move(track);
	});

	auto rtpConfig = std::make_shared<RtpPacketizationConfig>(
	    Ssrc, "loss", isAudio(codec) ? 111 : 96, isAudio(codec) ? 48000 : 90000);
	// Sequence numbers wrap during the run for WrapLoss, and stay far from the wrap otherwise
	rtpConfig->sequenceNumber = pattern == Pattern::WrapLoss ? uint16_t(65535 - 20) : uint16_t(1000);
	auto loss = std::make_shared<LossHandler>(pattern);

	auto local = sender->addTrack(makeDescription(codec));
	local->setMediaHandler(makePacketizer(codec, rtpConfig));
	local->chainMediaHandler(loss);
	sender->setLocalDescription();

	const bool open = waitFor(
	    [&]() {
		    std::lock_guard lock(mutex);
		    return local->isOpen() && remote && remote->isOpen();
	    },
	    10s);

	std::map<uint32_t, binary> sent;
	if (open) {
		for (int i = 0; i < FrameCount; ++i) {
			const uint32_t timestamp = uint32_t(i) * timestampStep(codec);
			binary frame = makeFrame(codec, i);
			sent.emplace(timestamp, frame);
			local->sendFrame(std::move(frame), FrameInfo(timestamp));
			std::this_thread::sleep_for(4ms);
		}
		// Wait for every frame the pattern left intact, then a little longer for stragglers
		const size_t expected = sent.size() - loss->affected().size();
		waitFor(
		    [&]() {
			    std::lock_guard lock(mutex);
			    return received.size() >= expected;
		    },
		    3s);
		std::this_thread::sleep_for(200ms);
	}

	receiver->resetCallbacks();
	sender->close();
	receiver->close();
	if (!open)
		FAIL("tracks did not open");

	std::vector<std::pair<uint32_t, binary>> frames;
	{
		std::lock_guard lock(mutex);
		frames = received;
	}

	// 1. No corruption, no duplicates
	std::set<uint32_t> delivered;
	int corrupted = 0;
	int duplicated = 0;
	string firstCorrupted;
	for (const auto &[timestamp, data] : frames) {
		auto it = sent.find(timestamp);
		if (it == sent.end() || it->second != data) {
			if (++corrupted == 1) {
				std::ostringstream out;
				out << "frame " << timestamp / timestampStep(codec) << ": received " << data.size()
				    << " bytes";
				if (it != sent.end()) {
					size_t prefix = 0;
					while (prefix < data.size() && prefix < it->second.size() &&
					       data[prefix] == it->second[prefix])
						++prefix;
					out << ", sent " << it->second.size() << ", identical for the first " << prefix;
				}
				firstCorrupted = out.str();
			}
		}
		if (!delivered.insert(timestamp).second)
			++duplicated;
	}
	if (corrupted > 0)
		FAIL(std::to_string(corrupted) + " corrupted frames, first: " + firstCorrupted);
	CHECK_EQ(duplicated, 0);

	// 2. No collateral loss
	const auto affected = loss->affected();
	int missing = 0;
	for (const auto &[timestamp, data] : sent)
		if (!affected.count(timestamp) && !delivered.count(timestamp))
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
