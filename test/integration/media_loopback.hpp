/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Shared helpers for the end-to-end media tests: one track per codec between two PeerConnections on loopback,
// a media handler of the test's choosing chained after the sender's packetizer, and every received frame recorded.

#ifndef RTC_TEST_INTEGRATION_MEDIA_LOOPBACK_H
#define RTC_TEST_INTEGRATION_MEDIA_LOOPBACK_H

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#if RTC_ENABLE_MEDIA

namespace media_loopback {

using namespace rtc;
using namespace std::chrono_literals;

enum class Codec { VP8, VP9, AV1, H264, H265, Opus };

const SSRC Ssrc = 4242;
const int FrameCount = 50;
const size_t VideoFrameSize = 3500; // 3 or more packets at the default 1200-byte fragment size
const size_t AudioFrameSize = 120;

inline bool isAudio(Codec codec) { return codec == Codec::Opus; }

inline uint32_t timestampStep(Codec codec) { return isAudio(codec) ? 960 : 3000; }

// Frames a test damages: only frames 5 to 44, every fifth, so that clean frames surround each damaged one
inline bool isTarget(int frame) { return frame >= 5 && frame < FrameCount - 5 && frame % 5 == 0; }

// Random payload without zero bytes, so H264/H265 frames hold exactly one NAL unit
inline binary randomBytes(int seed, size_t size) {
	std::mt19937 rng(seed);
	std::uniform_int_distribution<int> dist(1, 255);
	binary data(size);
	for (auto &b : data)
		b = byte(dist(rng));
	return data;
}

inline binary makeFrame(Codec codec, int index) {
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

inline Description::Media makeDescription(Codec codec) {
	if (isAudio(codec)) {
		Description::Audio audio("audio", Description::Direction::SendRecv);
		audio.addOpusCodec(111);
		audio.addSSRC(Ssrc, "loopback");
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
	video.addSSRC(Ssrc, "loopback");
	return video;
}

inline shared_ptr<MediaHandler> makePacketizer(Codec codec,
                                               shared_ptr<RtpPacketizationConfig> config) {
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

inline shared_ptr<MediaHandler> makeDepacketizer(Codec codec) {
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

inline const RtpHeader *header(const message_ptr &message) {
	return reinterpret_cast<const RtpHeader *>(message->data());
}

// RTP packets of one frame per outgoing() call, RTCP and anything else passed through untouched
class FrameHandler : public MediaHandler {
public:
	void outgoing(message_vector &messages, [[maybe_unused]] const message_callback &send) final {
		message_vector frame;
		message_vector result;
		for (auto &message : messages) {
			if (message->type == Message::Control || message->size() < sizeof(RtpHeader))
				result.push_back(std::move(message));
			else
				frame.push_back(std::move(message));
		}
		if (!frame.empty())
			onFrame(mIndex++, frame, result);
		messages.swap(result);
	}

	// Frame indexes the handler damaged
	std::set<int> touched() const {
		std::lock_guard lock(mMutex);
		return mTouched;
	}

protected:
	// Move the packets of frame `index` to `result`, changed as the test wants
	virtual void onFrame(int index, message_vector &frame, message_vector &result) = 0;

	void touch(int index) {
		std::lock_guard lock(mMutex);
		mTouched.insert(index);
	}

private:
	int mIndex = 0;
	mutable std::mutex mMutex;
	std::set<int> mTouched;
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

inline void link(shared_ptr<PeerConnection> from, shared_ptr<PeerConnection> to) {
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

struct Stream {
	std::vector<binary> sent; // frame i was sent with RTP timestamp i * timestampStep(codec)
	std::vector<std::pair<uint32_t, binary>> received;
};

// Passes every packet through untouched
class PassHandler final : public FrameHandler {
	void onFrame(int, message_vector &frame, message_vector &result) override {
		for (auto &packet : frame)
			result.push_back(std::move(packet));
	}
};

struct StreamOptions {
	// Signals the two PeerConnections to each other; both directions are linked directly by default
	std::function<void(shared_ptr<PeerConnection> sender, shared_ptr<PeerConnection> receiver)> connect;
	std::function<void(int frame)> beforeFrame; // called before each frame is sent
	std::chrono::milliseconds frameInterval = 4ms;
	std::chrono::milliseconds wait = 3s; // how long to wait for the untouched frames after the last one
	Configuration config;
};

// Streams FrameCount frames through `handler`, waits for every frame it left untouched, and returns what arrived
inline Stream stream(Codec codec, shared_ptr<FrameHandler> handler, uint16_t firstSequenceNumber,
                     StreamOptions options = {}) {
	Configuration config = options.config;
	if (config.bindAddress.value_or("").empty())
		config.bindAddress = "127.0.0.1";
	auto sender = std::make_shared<PeerConnection>(config);
	auto receiver = std::make_shared<PeerConnection>(config);
	if (options.connect) {
		options.connect(sender, receiver);
	} else {
		link(sender, receiver);
		link(receiver, sender);
	}

	auto mutex = std::make_shared<std::mutex>();
	auto received = std::make_shared<std::vector<std::pair<uint32_t, binary>>>();
	auto remote = std::make_shared<shared_ptr<Track>>();
	receiver->onTrack([=](shared_ptr<Track> track) {
		track->setMediaHandler(makeDepacketizer(codec));
		track->onFrame([=](binary data, FrameInfo info) {
			std::lock_guard lock(*mutex);
			received->emplace_back(info.timestamp, std::move(data));
		});
		std::lock_guard lock(*mutex);
		*remote = std::move(track);
	});

	auto rtpConfig = std::make_shared<RtpPacketizationConfig>(
	    Ssrc, "loopback", isAudio(codec) ? 111 : 96, isAudio(codec) ? 48000 : 90000);
	rtpConfig->sequenceNumber = firstSequenceNumber;

	auto local = sender->addTrack(makeDescription(codec));
	local->setMediaHandler(makePacketizer(codec, rtpConfig));
	local->chainMediaHandler(handler);
	sender->setLocalDescription();

	const bool open = waitFor(
	    [&]() {
		    std::lock_guard lock(*mutex);
		    return local->isOpen() && *remote && (*remote)->isOpen();
	    },
	    10s);

	Stream result;
	if (open) {
		for (int i = 0; i < FrameCount; ++i) {
			if (options.beforeFrame)
				options.beforeFrame(i);
			binary frame = makeFrame(codec, i);
			result.sent.push_back(frame);
			try {
				local->sendFrame(std::move(frame), FrameInfo(uint32_t(i) * timestampStep(codec)));
			} catch (const std::exception &) {
				// A sender refusing a damaged packet is fine: the frame then counts as lost
			}
			std::this_thread::sleep_for(options.frameInterval);
		}
		// Wait for every frame the handler left intact, then a little longer for stragglers
		const size_t expected = result.sent.size() - handler->touched().size();
		waitFor(
		    [&]() {
			    std::lock_guard lock(*mutex);
			    return received->size() >= expected;
		    },
		    options.wait);
		std::this_thread::sleep_for(200ms);
	}

	receiver->resetCallbacks();
	sender->close();
	receiver->close();
	if (!open)
		FAIL("tracks did not open");

	std::lock_guard lock(*mutex);
	result.received = *received;
	return result;
}

// "frame 5: received 2335 bytes, sent 3505, identical for the first 2335"
inline string describe(Codec codec, uint32_t timestamp, const binary &data, const binary *sent) {
	std::ostringstream out;
	out << "frame " << timestamp / timestampStep(codec) << ": received " << data.size() << " bytes";
	if (sent) {
		size_t prefix = 0;
		while (prefix < data.size() && prefix < sent->size() && data[prefix] == (*sent)[prefix])
			++prefix;
		out << ", sent " << sent->size() << ", identical for the first " << prefix;
	}
	return out.str();
}

} // namespace media_loopback

#endif // RTC_ENABLE_MEDIA

#endif
