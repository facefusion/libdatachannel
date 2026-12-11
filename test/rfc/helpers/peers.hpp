/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Two local peers with in-process signaling

#pragma once

#include "story.hpp"

namespace story {

class Peers {
public:
	rtc::Configuration config1, config2;

	// Called on every description before it is delivered to the other peer
	std::function<void(rtc::Description &)> mangleOffer;  // offers, both directions
	std::function<void(rtc::Description &)> mangleAnswer; // answers, both directions
	// Raw SDP rewriting, applied after mangleOffer/mangleAnswer
	std::function<string(string)> rewriteSdp;
	// Called on every candidate before it is delivered, return nullopt to drop it
	std::function<std::optional<rtc::Candidate>(int from, rtc::Candidate)> mapCandidate;
	// When false, candidates are not trickled: the complete description is sent once gathering
	// is complete (RFC 8838 "half trickle" / classic ICE)
	bool trickle = true;
	bool log = true;

	std::unique_ptr<rtc::PeerConnection> pc1, pc2;

	Peers() = default;
	Peers(const Peers &) = delete;
	~Peers() { close(); }

	void create() {
		pc1 = std::make_unique<rtc::PeerConnection>(config1);
		pc2 = std::make_unique<rtc::PeerConnection>(config2);
		wire(1, *pc1, *pc2);
		wire(2, *pc2, *pc1);
	}

	void close() {
		if (pc1)
			pc1->close();
		if (pc2)
			pc2->close();
		if (pc1)
			waitFor([this] { return pc1->state() == rtc::PeerConnection::State::Closed; }, 2s);
		if (pc2)
			waitFor([this] { return pc2->state() == rtc::PeerConnection::State::Closed; }, 2s);
		pc1.reset();
		pc2.reset();
	}

	bool connected() const {
		return pc1 && pc2 && pc1->state() == rtc::PeerConnection::State::Connected &&
		       pc2->state() == rtc::PeerConnection::State::Connected;
	}

	bool waitConnected(std::chrono::milliseconds timeout = std::chrono::milliseconds(10000)) {
		return waitFor([this] { return connected(); }, timeout);
	}

	vector<string> errors() {
		std::lock_guard lock(mMutex);
		return mErrors;
	}

	vector<rtc::Candidate> localCandidates(int peer) {
		std::lock_guard lock(mMutex);
		return peer == 1 ? mCandidates1 : mCandidates2;
	}

	vector<string> descriptions(int peer) {
		std::lock_guard lock(mMutex);
		return peer == 1 ? mDescriptions1 : mDescriptions2;
	}

	vector<rtc::PeerConnection::SignalingState> signalingStates(int peer) {
		std::lock_guard lock(mMutex);
		return peer == 1 ? mSignaling1 : mSignaling2;
	}

	// Applies mapCandidate to the candidates embedded in a description
	void mapDescriptionCandidates(int from, rtc::Description &desc) {
		if (!mapCandidate)
			return;
		auto candidates = desc.extractCandidates();
		bool ended = desc.ended();
		for (auto &c : candidates)
			if (auto mapped = mapCandidate(from, c))
				desc.addCandidate(*mapped);
		if (ended)
			desc.endCandidates();
	}

private:
	void deliver(int from, rtc::Description desc, rtc::PeerConnection &remote) {
		if (desc.type() == rtc::Description::Type::Offer && mangleOffer)
			mangleOffer(desc);
		if (desc.type() == rtc::Description::Type::Answer && mangleAnswer)
			mangleAnswer(desc);
		mapDescriptionCandidates(from, desc);
		string sdp = string(desc);
		string type = desc.typeString();
		if (rewriteSdp)
			sdp = rewriteSdp(sdp);
		if (log)
			std::cout << "    Description " << from << " (" << type << "):\n" << sdp;
		{
			std::lock_guard lock(mMutex);
			(from == 1 ? mDescriptions1 : mDescriptions2).push_back(sdp);
		}
		try {
			remote.setRemoteDescription(rtc::Description(sdp, type));
		} catch (const std::exception &e) {
			std::lock_guard lock(mMutex);
			mErrors.push_back(string("setRemoteDescription: ") + e.what());
		}
	}

	void wire(int id, rtc::PeerConnection &local, rtc::PeerConnection &remote) {
		local.onLocalDescription([this, id, &local, &remote](rtc::Description desc) {
			if (!trickle) {
				// Wait for gathering to complete and send the complete description
				std::thread([this, id, &local, &remote, type = desc.type()]() {
					waitFor([&] {
						return local.gatheringState() ==
						       rtc::PeerConnection::GatheringState::Complete;
					});
					if (auto full = local.localDescription()) {
						full->hintType(type);
						deliver(id, *full, remote);
					}
				}).detach();
				return;
			}
			deliver(id, std::move(desc), remote);
		});
		local.onLocalCandidate([this, id, &remote](rtc::Candidate candidate) {
			{
				std::lock_guard lock(mMutex);
				(id == 1 ? mCandidates1 : mCandidates2).push_back(candidate);
			}
			if (!trickle)
				return;
			std::optional<rtc::Candidate> mapped = candidate;
			if (mapCandidate)
				mapped = mapCandidate(id, candidate);
			if (!mapped)
				return;
			if (log)
				std::cout << "    Candidate " << id << ": " << string(*mapped) << std::endl;
			try {
				remote.addRemoteCandidate(*mapped);
			} catch (const std::exception &e) {
				std::lock_guard lock(mMutex);
				mErrors.push_back(string("addRemoteCandidate: ") + e.what());
			}
		});
		local.onSignalingStateChange([this, id](rtc::PeerConnection::SignalingState state) {
			std::lock_guard lock(mMutex);
			(id == 1 ? mSignaling1 : mSignaling2).push_back(state);
		});
	}

	std::mutex mMutex;
	vector<string> mErrors;
	vector<rtc::Candidate> mCandidates1, mCandidates2;
	vector<string> mDescriptions1, mDescriptions2;
	vector<rtc::PeerConnection::SignalingState> mSignaling1, mSignaling2;
};

} // namespace story
