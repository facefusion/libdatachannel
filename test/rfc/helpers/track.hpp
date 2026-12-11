/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Media helpers for the RFC story tests: a sender track on peer 1 and its receiving track on peer 2

#pragma once

#include "peers.hpp"
#include "rtp.hpp"

#if RTC_ENABLE_MEDIA

namespace story {

// Collects every message seen by a track, split into RTP and RTCP
class Inbox {
public:
	void push(rtc::binary b) {
		std::lock_guard lock(mMutex);
		if (rtc::IsRtcp(b))
			mRtcp.push_back(std::move(b));
		else
			mRtp.push_back(std::move(b));
	}

	vector<rtc::binary> rtp() {
		std::lock_guard lock(mMutex);
		return mRtp;
	}

	vector<rtc::binary> rtcp() {
		std::lock_guard lock(mMutex);
		return mRtcp;
	}

	// Individual RTCP packets of the given type, split out of compound packets
	vector<rtc::binary> rtcpPackets(uint8_t payloadType) {
		vector<rtc::binary> out;
		for (const auto &compound : rtcp()) {
			size_t pos = 0;
			while (pos + 4 <= compound.size()) {
				auto *h = reinterpret_cast<const rtc::RtcpHeader *>(compound.data() + pos);
				size_t len = h->lengthInBytes();
				if (len < 4 || pos + len > compound.size())
					break;
				if (h->payloadType() == payloadType)
					out.emplace_back(compound.begin() + pos, compound.begin() + pos + len);
				pos += len;
			}
		}
		return out;
	}

private:
	std::mutex mMutex;
	vector<rtc::binary> mRtp, mRtcp;
};

struct MediaSetup {
	rtc::SSRC ssrc = 42424242;
	uint8_t payloadType = 96;
	string mid = "video";
	string cname = "story-cname";
	bool audio = false;
	std::optional<uint8_t> rtxPayloadType;
	std::optional<rtc::SSRC> rtxSsrc;
	// Media handler installed on the receiving track when it appears
	std::function<std::shared_ptr<rtc::MediaHandler>()> receiverHandler;
};

// A sendonly track from peer 1 to peer 2
class MediaPair {
public:
	MediaPair(Peers &peers, MediaSetup setup = {}) : mPeers(peers), mSetup(std::move(setup)) {}

	rtc::Description::Media description() const {
		if (mSetup.audio) {
			rtc::Description::Audio media(mSetup.mid, rtc::Description::Direction::SendOnly);
			media.addOpusCodec(mSetup.payloadType);
			media.addSSRC(mSetup.ssrc, mSetup.cname);
			return media;
		}
		rtc::Description::Video media(mSetup.mid, rtc::Description::Direction::SendOnly);
		media.addH264Codec(mSetup.payloadType);
		if (mSetup.rtxPayloadType)
			media.addRtxCodec(*mSetup.rtxPayloadType, mSetup.payloadType, 90000);
		media.addSSRC(mSetup.ssrc, mSetup.cname);
		if (mSetup.rtxSsrc)
			media.addRtxSSRC(mSetup.ssrc, *mSetup.rtxSsrc);
		return media;
	}

	// Registers the receiving side; call before negotiation starts
	void listen() {
		mPeers.pc2->onTrack([this](std::shared_ptr<rtc::Track> track) {
			track->onMessage([this](rtc::binary b) { receiverInbox.push(std::move(b)); },
			                 nullptr);
			if (mSetup.receiverHandler)
				track->setMediaHandler(mSetup.receiverHandler());
			std::atomic_store(&receiver, track);
		});
	}

	// Adds the sender track to peer 1 (this starts negotiation)
	std::shared_ptr<rtc::Track> addSender() {
		sender = mPeers.pc1->addTrack(description());
		sender->onMessage([this](rtc::binary b) { senderInbox.push(std::move(b)); }, nullptr);
		return sender;
	}

	bool open(std::chrono::milliseconds timeout = std::chrono::milliseconds(10000)) {
		return waitFor(
		    [this] {
			    auto r = std::atomic_load(&receiver);
			    return r && r->isOpen() && sender && sender->isOpen();
		    },
		    timeout);
	}

	// Convenience: listen, add the sender, negotiate and wait for the tracks to open
	bool start(std::shared_ptr<rtc::MediaHandler> senderHandler = nullptr) {
		listen();
		addSender();
		if (senderHandler)
			sender->setMediaHandler(senderHandler);
		mPeers.pc1->setLocalDescription();
		return open();
	}

	bool sendRtp(uint16_t seq, const vector<uint8_t> &payload, uint32_t timestamp = 0) {
		auto packet = makeRtp(mSetup.payloadType, seq, timestamp ? timestamp : seq * 3000u,
		                      mSetup.ssrc, payload);
		return sender->send(packet);
	}

	const MediaSetup &setup() const { return mSetup; }

	std::shared_ptr<rtc::Track> sender;
	std::shared_ptr<rtc::Track> receiver;
	Inbox senderInbox;   // RTCP coming back to the sender
	Inbox receiverInbox; // RTP and RTCP reaching the receiver

private:
	Peers &mPeers;
	MediaSetup mSetup;
};

} // namespace story

#endif
