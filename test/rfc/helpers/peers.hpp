/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Two local peers with in-process signaling

#pragma once

#include "harness.hpp"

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

	std::unique_ptr<rtc::PeerConnection> pc1, pc2;

	Peers() = default;
	Peers(const Peers &) = delete;

	~Peers() {
		for (auto *pc : {pc1.get(), pc2.get()})
			if (pc)
				pc->close();
		for (auto *pc : {pc1.get(), pc2.get()})
			if (pc)
				waitFor([pc] { return pc->state() == rtc::PeerConnection::State::Closed; }, 2s);
	}

	void create() {
		pc1 = std::make_unique<rtc::PeerConnection>(config1);
		pc2 = std::make_unique<rtc::PeerConnection>(config2);
		wire(1, *pc1, *pc2);
		wire(2, *pc2, *pc1);
	}

	bool connected() const {
		return pc1 && pc2 && pc1->state() == rtc::PeerConnection::State::Connected &&
		       pc2->state() == rtc::PeerConnection::State::Connected;
	}

	bool waitConnected(std::chrono::milliseconds timeout = 10s) {
		return waitFor([this] { return connected(); }, timeout);
	}

	// What peer 1 or 2 sent and went through, and the errors raised by the other peer
	vector<string> descriptions(int peer) { return read(peer, &Log::descriptions); }
	vector<rtc::Candidate> localCandidates(int peer) { return read(peer, &Log::candidates); }
	vector<rtc::PeerConnection::SignalingState> signalingStates(int peer) { return read(peer, &Log::states); }

	vector<string> errors() {
		std::lock_guard lock(mMutex);
		return mErrors;
	}

private:
	struct Log {
		vector<string> descriptions;
		vector<rtc::Candidate> candidates;
		vector<rtc::PeerConnection::SignalingState> states;
	};

	template <class T> T read(int peer, T Log::*field) {
		std::lock_guard lock(mMutex);
		return mLogs[peer - 1].*field;
	}

	void error(const string &what) {
		std::lock_guard lock(mMutex);
		mErrors.push_back(what);
	}

	std::optional<rtc::Candidate> map(int from, rtc::Candidate c) {
		return mapCandidate ? mapCandidate(from, std::move(c)) : std::make_optional(std::move(c));
	}

	void deliver(int from, rtc::Description desc, rtc::PeerConnection &remote) {
		if (desc.type() == rtc::Description::Type::Offer && mangleOffer)
			mangleOffer(desc);
		if (desc.type() == rtc::Description::Type::Answer && mangleAnswer)
			mangleAnswer(desc);
		bool ended = desc.ended();
		for (auto &c : desc.extractCandidates())
			if (auto mapped = map(from, c))
				desc.addCandidate(*mapped);
		if (ended)
			desc.endCandidates();
		string sdp = rewriteSdp ? rewriteSdp(string(desc)) : string(desc);
		std::cout << "    Description " << from << " (" << desc.typeString() << "):\n" << sdp;
		{
			std::lock_guard lock(mMutex);
			mLogs[from - 1].descriptions.push_back(sdp);
		}
		try {
			remote.setRemoteDescription(rtc::Description(sdp, desc.typeString()));
		} catch (const std::exception &e) {
			error(string("setRemoteDescription: ") + e.what());
		}
	}

	void wire(int id, rtc::PeerConnection &local, rtc::PeerConnection &remote) {
		local.onLocalDescription([this, id, &local, &remote](rtc::Description desc) {
			if (trickle)
				return deliver(id, std::move(desc), remote);
			// Wait for gathering to complete and send the complete description
			std::thread([this, id, &local, &remote, type = desc.type()]() {
				waitFor([&] { return local.gatheringState() == rtc::PeerConnection::GatheringState::Complete; });
				if (auto full = local.localDescription()) {
					full->hintType(type);
					deliver(id, *full, remote);
				}
			}).detach();
		});
		local.onLocalCandidate([this, id, &remote](rtc::Candidate candidate) {
			{
				std::lock_guard lock(mMutex);
				mLogs[id - 1].candidates.push_back(candidate);
			}
			auto mapped = trickle ? map(id, std::move(candidate)) : std::nullopt;
			if (!mapped)
				return;
			std::cout << "    Candidate " << id << ": " << string(*mapped) << std::endl;
			try {
				remote.addRemoteCandidate(*mapped);
			} catch (const std::exception &e) {
				error(string("addRemoteCandidate: ") + e.what());
			}
		});
		local.onSignalingStateChange([this, id](rtc::PeerConnection::SignalingState state) {
			std::lock_guard lock(mMutex);
			mLogs[id - 1].states.push_back(state);
		});
	}

	std::mutex mMutex;
	Log mLogs[2];
	vector<string> mErrors;
};

} // namespace story
