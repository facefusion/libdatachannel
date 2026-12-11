/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RTP helpers

#pragma once

#include "encoding.hpp"
#include "story.hpp"

namespace story {

inline rtc::binary makeRtp(uint8_t payloadType, uint16_t seq, uint32_t timestamp, rtc::SSRC ssrc,
                           const vector<uint8_t> &payload, bool marker = false) {
	rtc::binary packet(sizeof(rtc::RtpHeader) + payload.size());
	auto *rtp = reinterpret_cast<rtc::RtpHeader *>(packet.data());
	rtp->preparePacket();
	rtp->setPayloadType(payloadType);
	rtp->setSeqNumber(seq);
	rtp->setTimestamp(timestamp);
	rtp->setSsrc(ssrc);
	rtp->setMarker(marker);
	std::memcpy(packet.data() + sizeof(rtc::RtpHeader), payload.data(), payload.size());
	return packet;
}

inline vector<uint8_t> bytesOf(const rtc::binary &b) {
	vector<uint8_t> out(b.size());
	std::memcpy(out.data(), b.data(), b.size());
	return out;
}

inline bool contains(const vector<uint8_t> &haystack, const vector<uint8_t> &needle) {
	return !needle.empty() &&
	       std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) !=
	           haystack.end();
}

// Requests retransmission of every gap in the sequence numbers, as a receiving application would
// do with RTCP NACK (RFC 4585)
class NackOnGap final : public rtc::MediaHandler {
public:
	explicit NackOnGap(std::optional<rtc::SSRC> only = std::nullopt) : mOnly(only) {}

	void incoming(rtc::message_vector &messages, const rtc::message_callback &send) override {
		for (auto &msg : messages) {
			if (msg->type == rtc::Message::Control || msg->size() < sizeof(rtc::RtpHeader))
				continue;
			auto *rtp = reinterpret_cast<const rtc::RtpHeader *>(msg->data());
			if (mOnly && rtp->ssrc() != *mOnly)
				continue;
			uint16_t seq = rtp->seqNumber();
			if (!mStarted) {
				mStarted = true;
				mMax = seq;
				continue;
			}
			uint16_t delta = seq - mMax;
			if (delta == 0 || delta >= 0x8000)
				continue;
			for (uint16_t d = 1; d < delta; ++d) {
				auto message = rtc::make_message(rtc::RtcpNack::Size(1), rtc::Message::Control);
				auto *nack = reinterpret_cast<rtc::RtcpNack *>(message->data());
				nack->preparePacket(rtp->ssrc(), 1);
				unsigned int fciCount = 0;
				uint16_t fciPid = 0;
				nack->addMissingPacket(&fciCount, &fciPid, uint16_t(mMax + d));
				send(message);
			}
			mMax = seq;
		}
	}

private:
	std::optional<rtc::SSRC> mOnly;
	bool mStarted = false;
	uint16_t mMax = 0;
};

} // namespace story
