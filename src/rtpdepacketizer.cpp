/**
 * Copyright (c) 2024 Paul-Louis Ageneau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#if RTC_ENABLE_MEDIA

#include "rtpdepacketizer.hpp"
#include "rtp.hpp"

#include "impl/logcounter.hpp"

namespace rtc {

namespace {

// Packets that arrive this far behind the next expected sequence number mean the stream restarted
const int16_t MaxReorderDistance = 1024;

// Bound on the packets held while waiting for missing ones
const size_t MaxBufferedPackets = 4096;

const RtpHeader *rtpHeader(const message_ptr &message) {
	return reinterpret_cast<const RtpHeader *>(message->data());
}

// Returns the end of the frame starting at first: the packets that follow in sequence order with
// the same timestamp, up to and including the first one with the marker bit
template <typename Iterator> Iterator frameEnd(Iterator first, Iterator last) {
	uint32_t timestamp = rtpHeader(*first)->timestamp();
	for (auto it = first; it != last; ++it) {
		if (rtpHeader(*it)->timestamp() != timestamp)
			return it;
		if (rtpHeader(*it)->marker())
			return std::next(it);
	}
	return last;
}

// A frame is complete when its sequence numbers are contiguous and its last packet carries the
// marker bit. Packets lost before the first one are detected by each depacketizer.
template <typename Iterator> bool isComplete(Iterator first, Iterator last) {
	if (first == last)
		return false;

	uint16_t expectedSeqNumber = rtpHeader(*first)->seqNumber();
	for (auto it = first; it != last; ++it) {
		if (rtpHeader(*it)->seqNumber() != expectedSeqNumber)
			return false; // missing packet(s)

		expectedSeqNumber = uint16_t(expectedSeqNumber + 1);
	}

	return rtpHeader(*std::prev(last))->marker();
}

} // namespace

RtpDepacketizer::RtpDepacketizer() : mClockRate(0) {}

RtpDepacketizer::RtpDepacketizer(uint32_t clockRate) : mClockRate(clockRate) {}

RtpDepacketizer::~RtpDepacketizer() {}

void RtpDepacketizer::incoming(message_vector &messages,
                               [[maybe_unused]] const message_callback &send) {
	message_vector result;
	for (auto &message : messages) {
		if (message->type == Message::Control) {
			result.push_back(std::move(message));
			continue;
		}

		if (message->size() < sizeof(RtpHeader)) {
			PLOG_VERBOSE << "RTP packet is too small, size=" << message->size();
			continue;
		}

		auto header = reinterpret_cast<const rtc::RtpHeader *>(message->data());
		if (message->size() < header->getSize())
			continue; // truncated header

		auto totalHeaderSize = header->getSize() + header->getExtensionHeaderSize(message->size());
		if (message->size() < totalHeaderSize)
			continue; // truncated header

		size_t paddingSize = 0;
		if (header->padding())
			paddingSize = std::to_integer<uint8_t>(message->back());

		if (message->size() < totalHeaderSize + paddingSize)
			continue; // invalid padding

		result.push_back(make_message(message->begin() + totalHeaderSize,
		                              message->end() - paddingSize,
		                              createFrameInfo(header->timestamp(), header->payloadType())));
	}

	messages.swap(result);
}

shared_ptr<FrameInfo> RtpDepacketizer::createFrameInfo(uint32_t timestamp,
                                                       uint8_t payloadType) const {
	auto frameInfo = std::make_shared<FrameInfo>(timestamp);
	if (mClockRate > 0)
		frameInfo->timestampSeconds =
		    std::chrono::duration<double>(double(timestamp) / double(mClockRate));
	frameInfo->payloadType = payloadType;
	return frameInfo;
}

VideoRtpDepacketizer::VideoRtpDepacketizer() : RtpDepacketizer(ClockRate) {}

VideoRtpDepacketizer::~VideoRtpDepacketizer() {}

void VideoRtpDepacketizer::incoming(message_vector &messages,
                                    [[maybe_unused]] const message_callback &send) {
	message_vector result;
	for (auto message : messages) {
		if (message->type == Message::Control) {
			result.push_back(std::move(message));
			continue;
		}

		if (message->size() < sizeof(RtpHeader)) {
			PLOG_VERBOSE << "RTP packet is too small, size=" << message->size();
			continue;
		}

		auto header = reinterpret_cast<const RtpHeader *>(message->data());
		if (message->size() < header->getSize())
			continue; // truncated header

		if (mNextSeqNumber) {
			int16_t diff = int16_t(header->seqNumber() - *mNextSeqNumber);
			if (diff < 0) {
				if (diff > -MaxReorderDistance) {
					PLOG_VERBOSE << "Dropping late video packet, seq=" << header->seqNumber();
					continue;
				}

				PLOG_DEBUG << "Video sequence numbers jumped back, restarting depacketization";
				mBuffer.clear();
				mNextSeqNumber.reset();
			}
		}

		// A packet appended in order without the marker bit cannot complete a frame, so frames are
		// only checked on a marker, a reordered packet, or when the window is full
		bool inOrder = mBuffer.empty() ||
		               int16_t(header->seqNumber() - rtpHeader(*mBuffer.rbegin())->seqNumber()) > 0;
		mBuffer.insert(std::move(message));
		if (header->marker() || !inOrder || mBuffer.size() > MaxBufferedPackets)
			process(result);
	};

	messages.swap(result);
}

void VideoRtpDepacketizer::process(message_vector &result) {
	while (!mBuffer.empty()) {
		auto first = mBuffer.begin();
		auto last = frameEnd(first, mBuffer.end());

		// The frame follows the previous one without a gap: deliver it as soon as it is complete.
		// The first frame of the stream has no previous one, so its leading packets may still be
		// in flight: it waits like a frame after a gap.
		bool continuous = mNextSeqNumber && rtpHeader(*first)->seqNumber() == *mNextSeqNumber;
		if (continuous && isComplete(first, last)) {
			mNextSeqNumber = uint16_t(rtpHeader(*std::prev(last))->seqNumber() + 1);
			auto frame = take(first, last);
			emit(frame, result);
			continue;
		}

		// Otherwise, wait for missing packets until a newer frame is complete
		auto next = last;
		while (next != mBuffer.end() && !isComplete(next, frameEnd(next, mBuffer.end())))
			next = frameEnd(next, mBuffer.end());

		if (next == mBuffer.end()) {
			if (mBuffer.size() <= MaxBufferedPackets)
				break;

			next = last; // too many packets held: give up on the first frame
		}

		mNextSeqNumber = next != mBuffer.end()
		                     ? rtpHeader(*next)->seqNumber()
		                     : uint16_t(rtpHeader(*std::prev(next))->seqNumber() + 1);

		// Give up on the frames before the newer one: complete ones may still have lost their
		// first packets, which the depacketizer detects, incomplete ones are dropped
		while (first != next) {
			last = frameEnd(first, next);
			auto frame = take(first, last);
			if (isComplete(frame.begin(), frame.end()))
				emit(frame, result);
			else
				PLOG_VERBOSE << "Dropping incomplete video frame";

			first = last;
		}
	}
}

VideoRtpDepacketizer::message_buffer VideoRtpDepacketizer::take(message_buffer::iterator first,
                                                                message_buffer::iterator last) {
	// Move the nodes out of the window instead of copying them
	message_buffer frame;
	while (first != last)
		frame.insert(frame.end(), mBuffer.extract(first++));

	return frame;
}

void VideoRtpDepacketizer::emit(message_buffer &frame, message_vector &result) {
	try {
		if (auto message = reassemble(frame))
			result.push_back(std::move(message));
	} catch (const std::exception &e) {
		// A malformed packet must not stop the stream: drop the frame and go on
		PLOG_WARNING << "Dropping malformed video frame: " << e.what();
	}
}

bool VideoRtpDepacketizer::sequence_cmp::operator()(message_ptr a, message_ptr b) const {
	assert(a->size() >= sizeof(RtpHeader) && b->size() >= sizeof(RtpHeader));
	auto ha = reinterpret_cast<const rtc::RtpHeader *>(a->data());
	auto hb = reinterpret_cast<const rtc::RtpHeader *>(b->data());
	int16_t d = int16_t(hb->seqNumber() - ha->seqNumber());
	return d > 0;
}

} // namespace rtc

#endif /* RTC_ENABLE_MEDIA */
