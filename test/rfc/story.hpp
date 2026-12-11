/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Story test harness for the RFC conformance tests in test/rfc/.
//
// Each story is written against the text of the RFC, not against the current behavior of the
// library: a story fails when the library does not do what the RFC requires.
//
// Tools:
// - Story: Given/When/Then narration and expectations that cite the RFC section
// - Peers: two local PeerConnections with in-process signaling, optional SDP and candidate rewriting
// - WireTap: a UDP relay between the two peers that records every datagram (with its DSCP mark)
//   and can drop, alter or duplicate datagrams, to check what goes on the wire
// - TcpClient / TcpServer: raw TCP sockets to talk WebSocket frames byte by byte

#pragma once

#include "rtc/rtc.hpp"
#include "rtc/rtp.hpp"

#include "../test.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define STORY_HAVE_SOCKETS 1
#else
#define STORY_HAVE_SOCKETS 0
#endif

namespace story {

using namespace std::chrono_literals;
using std::string;
using std::vector;

// ---------------------------------------------------------------------------------------------
// Narration and expectations

class Failure : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

class Skip : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

class Story {
public:
	Story(string rfc, string title) : mRfc(std::move(rfc)), mTitle(std::move(title)) {
		std::cout << "[" << mRfc << "] " << mTitle << std::endl;
	}

	void given(const string &text) { step("Given", text); }
	void when(const string &text) { step("When", text); }
	void then(const string &text) { step("Then", text); }
	void and_(const string &text) { step("And", text); }

	// Fails the story with a message that cites the section of the RFC that is violated
	void expect(bool condition, const string &section, const string &requirement) const {
		if (!condition)
			throw Failure(mRfc + " " + section + ": " + requirement);
		std::cout << "    ok  " << section << ": " << requirement << std::endl;
	}

	const string &rfc() const { return mRfc; }

private:
	void step(const char *keyword, const string &text) {
		std::cout << "  " << keyword << " " << text << std::endl;
	}

	string mRfc;
	string mTitle;
};

// Marks a story that documents a known deviation of the library from the RFC. The story is
// skipped and the deviation is printed, unless RTC_RFC_STORIES_RUN_GAPS is set in the environment.
inline void knownGap(const Story &s, const string &whatIsOff) {
	if (!std::getenv("RTC_RFC_STORIES_RUN_GAPS"))
		throw Skip("known gap, " + s.rfc() + ": " + whatIsOff);
}

inline TestResult run(const string &rfc, const string &title, std::function<void(Story &)> body) {
	try {
		Story s(rfc, title);
		body(s);
		return TestResult(true);
	} catch (const Skip &e) {
		std::cout << "  Skipped: " << e.what() << std::endl;
		return TestResult(true);
	} catch (const std::exception &e) {
		return TestResult(false, e.what());
	}
}

inline bool waitFor(std::function<bool()> predicate,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(10000)) {
	auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() >= deadline)
			return predicate();
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return true;
}

inline vector<string> sdpLines(const string &sdp) {
	vector<string> lines;
	std::istringstream in(sdp);
	string line;
	while (std::getline(in, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (!line.empty())
			lines.push_back(line);
	}
	return lines;
}

inline string joinSdp(const vector<string> &lines) {
	string out;
	for (const auto &l : lines)
		out += l + "\r\n";
	return out;
}

inline bool startsWith(const string &s, const string &prefix) {
	return s.compare(0, prefix.size(), prefix) == 0;
}

// Returns the lines of the m= section with the given index (0-based), m= line included
inline vector<string> mediaSection(const string &sdp, size_t index) {
	vector<string> section;
	size_t current = 0;
	bool inside = false;
	for (const auto &line : sdpLines(sdp)) {
		if (startsWith(line, "m=")) {
			if (inside)
				break;
			if (current++ == index)
				inside = true;
		}
		if (inside)
			section.push_back(line);
	}
	return section;
}

inline size_t mediaCount(const string &sdp) {
	size_t count = 0;
	for (const auto &line : sdpLines(sdp))
		if (startsWith(line, "m="))
			++count;
	return count;
}

inline vector<string> sessionSection(const string &sdp) {
	vector<string> section;
	for (const auto &line : sdpLines(sdp)) {
		if (startsWith(line, "m="))
			break;
		section.push_back(line);
	}
	return section;
}

inline std::optional<string> findAttribute(const vector<string> &lines, const string &name) {
	for (const auto &line : lines) {
		if (line == "a=" + name)
			return string();
		if (startsWith(line, "a=" + name + ":"))
			return line.substr(name.size() + 3);
	}
	return std::nullopt;
}

inline vector<string> findAttributes(const vector<string> &lines, const string &name) {
	vector<string> values;
	for (const auto &line : lines) {
		if (line == "a=" + name)
			values.push_back("");
		else if (startsWith(line, "a=" + name + ":"))
			values.push_back(line.substr(name.size() + 3));
	}
	return values;
}

// ---------------------------------------------------------------------------------------------
// RTP helpers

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

// ---------------------------------------------------------------------------------------------
// Wire classification (RFC 7983 demultiplexing, RFC 5761 RTP/RTCP)

enum class Kind { Stun, Dtls, Rtp, Rtcp, Other };

inline Kind classify(const vector<uint8_t> &d) {
	if (d.empty())
		return Kind::Other;
	uint8_t b = d[0];
	if (b <= 3)
		return Kind::Stun;
	if (b >= 20 && b <= 63)
		return Kind::Dtls;
	if (b >= 128 && b <= 191) {
		if (d.size() >= 2 && d[1] >= 192 && d[1] <= 223)
			return Kind::Rtcp;
		return Kind::Rtp;
	}
	return Kind::Other;
}

inline uint16_t be16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be24(const uint8_t *p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }
inline uint32_t be32(const uint8_t *p) {
	return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

struct DtlsHandshake {
	uint8_t recordContentType;
	uint16_t recordVersion;
	uint8_t msgType;
	vector<uint8_t> body; // only when the message is not fragmented
};

// Extracts the unencrypted DTLS handshake messages (epoch 0) from a datagram
inline vector<DtlsHandshake> parseDtlsHandshakes(const vector<uint8_t> &d) {
	vector<DtlsHandshake> out;
	size_t pos = 0;
	while (pos + 13 <= d.size()) {
		uint8_t type = d[pos];
		uint16_t version = be16(&d[pos + 1]);
		uint16_t epoch = be16(&d[pos + 3]);
		uint16_t length = be16(&d[pos + 11]);
		size_t body = pos + 13;
		if (body + length > d.size())
			break;
		if (type == 22 && epoch == 0 && length >= 12) {
			const uint8_t *h = &d[body];
			uint32_t msgLength = be24(h + 1);
			uint32_t fragOffset = be24(h + 6);
			uint32_t fragLength = be24(h + 9);
			DtlsHandshake hs{type, version, h[0], {}};
			if (fragOffset == 0 && fragLength == msgLength && 12 + fragLength <= length)
				hs.body.assign(h + 12, h + 12 + fragLength);
			out.push_back(std::move(hs));
		}
		pos = body + length;
	}
	return out;
}

struct Hello {
	uint16_t version = 0;
	vector<uint16_t> cipherSuites;          // ClientHello: offered, ServerHello: selected
	vector<std::pair<uint16_t, vector<uint8_t>>> extensions;

	const vector<uint8_t> *extension(uint16_t type) const {
		for (const auto &[t, data] : extensions)
			if (t == type)
				return &data;
		return nullptr;
	}
};

// Parses a DTLS ClientHello (msgType 1) or ServerHello (msgType 2) body
inline std::optional<Hello> parseHello(uint8_t msgType, const vector<uint8_t> &b) {
	try {
		Hello h;
		size_t p = 0;
		auto need = [&](size_t n) {
			if (p + n > b.size())
				throw std::out_of_range("hello");
		};
		need(2 + 32 + 1);
		h.version = be16(&b[p]);
		p += 2 + 32;
		size_t sidLen = b[p++];
		need(sidLen);
		p += sidLen;
		if (msgType == 1) {
			need(1);
			size_t cookieLen = b[p++];
			need(cookieLen + 2);
			p += cookieLen;
			size_t csLen = be16(&b[p]);
			p += 2;
			need(csLen);
			for (size_t i = 0; i + 1 < csLen; i += 2)
				h.cipherSuites.push_back(be16(&b[p + i]));
			p += csLen;
			need(1);
			size_t compLen = b[p++];
			need(compLen);
			p += compLen;
		} else {
			need(3);
			h.cipherSuites.push_back(be16(&b[p]));
			p += 3; // cipher suite + compression method
		}
		if (p + 2 <= b.size()) {
			size_t extLen = be16(&b[p]);
			p += 2;
			size_t end = std::min(b.size(), p + extLen);
			while (p + 4 <= end) {
				uint16_t type = be16(&b[p]);
				size_t len = be16(&b[p + 2]);
				p += 4;
				if (p + len > end)
					break;
				h.extensions.emplace_back(type, vector<uint8_t>(b.begin() + p, b.begin() + p + len));
				p += len;
			}
		}
		return h;
	} catch (const std::out_of_range &) {
		return std::nullopt;
	}
}

// STUN message (RFC 8489 section 5)
struct StunMessage {
	uint16_t type = 0;
	uint16_t length = 0;
	uint32_t cookie = 0;
	vector<uint8_t> transactionId;
	vector<std::pair<uint16_t, vector<uint8_t>>> attributes; // in order
	vector<size_t> attributeOffsets;                         // offset of each attribute header
	bool wellFormed = false;

	uint16_t method() const { return (type & 0x000F) | ((type & 0x00E0) >> 1) | ((type & 0x3E00) >> 2); }
	uint16_t cls() const { return ((type & 0x0010) >> 4) | ((type & 0x0100) >> 7); } // 0 req, 1 ind, 2 ok, 3 err

	const vector<uint8_t> *attribute(uint16_t t) const {
		for (const auto &[at, value] : attributes)
			if (at == t)
				return &value;
		return nullptr;
	}
};

inline StunMessage parseStun(const vector<uint8_t> &d) {
	StunMessage m;
	if (d.size() < 20)
		return m;
	m.type = be16(&d[0]);
	m.length = be16(&d[2]);
	m.cookie = be32(&d[4]);
	m.transactionId.assign(d.begin() + 8, d.begin() + 20);
	size_t pos = 20;
	while (pos + 4 <= d.size()) {
		uint16_t t = be16(&d[pos]);
		size_t len = be16(&d[pos + 2]);
		if (pos + 4 + len > d.size())
			return m;
		m.attributeOffsets.push_back(pos);
		m.attributes.emplace_back(t, vector<uint8_t>(d.begin() + pos + 4, d.begin() + pos + 4 + len));
		pos += 4 + ((len + 3) & ~size_t(3));
	}
	m.wellFormed = (pos == d.size());
	return m;
}

inline uint32_t crc32(const uint8_t *data, size_t size) {
	uint32_t crc = 0xFFFFFFFF;
	for (size_t i = 0; i < size; ++i) {
		crc ^= data[i];
		for (int k = 0; k < 8; ++k)
			crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
	}
	return ~crc;
}

// ---------------------------------------------------------------------------------------------
// Two local peers with in-process signaling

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

// ---------------------------------------------------------------------------------------------
// WireTap: a UDP relay between peer 1 and peer 2 on 127.0.0.1
//
// Peer 1's candidates are rewritten to point at socket s1 and peer 2's at socket s2:
// peer 1 sends to s2 and the tap forwards from s1 to peer 2, and the other way around.
// Each peer must be bound to 127.0.0.1 so it has a single host candidate.

#if STORY_HAVE_SOCKETS

class WireTap {
public:
	struct Datagram {
		int from;      // 1 or 2
		vector<uint8_t> data;
		int dscp;      // -1 if unknown
		Kind kind;
	};

	enum class Action { Forward, Drop };

	// Called for each datagram before it is forwarded, it may modify the data
	std::function<Action(int from, vector<uint8_t> &data)> filter;
	// Number of extra copies to send for a datagram (replay)
	std::function<int(int from, const vector<uint8_t> &data)> duplicate;

	WireTap() {
		mSocket[0] = openSocket();
		mSocket[1] = openSocket();
		mThread = std::thread([this] { loop(); });
	}

	~WireTap() {
		mStop = true;
		if (mThread.joinable())
			mThread.join();
		::close(mSocket[0]);
		::close(mSocket[1]);
	}

	WireTap(const WireTap &) = delete;

	// Configures the peer connections to only use 127.0.0.1 and routes them through the tap
	void attach(Peers &peers) {
		peers.config1.bindAddress = "127.0.0.1";
		peers.config2.bindAddress = "127.0.0.1";
		peers.mapCandidate = [this](int from, rtc::Candidate c) { return rewrite(from, c); };
	}

	std::optional<rtc::Candidate> rewrite(int from, rtc::Candidate c) {
		if (!c.isResolved())
			c.resolve(rtc::Candidate::ResolveMode::Simple);
		if (c.type() != rtc::Candidate::Type::Host ||
		    c.transportType() != rtc::Candidate::TransportType::Udp || c.address() != "127.0.0.1")
			return std::nullopt;
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(*c.port());
		{
			std::lock_guard lock(mMutex);
			mPeer[from - 1] = addr;
			mHasPeer[from - 1] = true;
		}
		c.changeAddress("127.0.0.1", localPort(from == 1 ? 0 : 1));
		return c;
	}

	vector<Datagram> datagrams() {
		std::lock_guard lock(mMutex);
		return mLog;
	}

	vector<Datagram> datagrams(Kind kind) {
		vector<Datagram> out;
		for (auto &d : datagrams())
			if (d.kind == kind)
				out.push_back(d);
		return out;
	}

	void clear() {
		std::lock_guard lock(mMutex);
		mLog.clear();
	}

private:
	static int openSocket() {
		int s = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (s < 0)
			throw std::runtime_error("WireTap: socket failed");
		int one = 1;
		::setsockopt(s, IPPROTO_IP, IP_RECVTOS, &one, sizeof(one));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
			throw std::runtime_error("WireTap: bind failed");
		return s;
	}

	uint16_t localPort(int index) const {
		sockaddr_in addr{};
		socklen_t len = sizeof(addr);
		::getsockname(mSocket[index], reinterpret_cast<sockaddr *>(&addr), &len);
		return ntohs(addr.sin_port);
	}

	void loop() {
		vector<uint8_t> buffer(65536);
		while (!mStop) {
			pollfd fds[2] = {{mSocket[0], POLLIN, 0}, {mSocket[1], POLLIN, 0}};
			if (::poll(fds, 2, 50) <= 0)
				continue;
			for (int i = 0; i < 2; ++i) {
				if (!(fds[i].revents & POLLIN))
					continue;
				// Socket 1 (index 0) faces peer 2, socket 2 (index 1) faces peer 1
				int from = (i == 0) ? 2 : 1;
				char control[256];
				iovec iov{buffer.data(), buffer.size()};
				sockaddr_in src{};
				msghdr msg{};
				msg.msg_name = &src;
				msg.msg_namelen = sizeof(src);
				msg.msg_iov = &iov;
				msg.msg_iovlen = 1;
				msg.msg_control = control;
				msg.msg_controllen = sizeof(control);
				ssize_t len = ::recvmsg(mSocket[i], &msg, 0);
				if (len < 0)
					continue;
				int dscp = -1;
				for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
					if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS)
						dscp = (*reinterpret_cast<uint8_t *>(CMSG_DATA(c))) >> 2;

				vector<uint8_t> data(buffer.begin(), buffer.begin() + len);
				Kind kind = classify(data);
				sockaddr_in dst{};
				bool known;
				{
					std::lock_guard lock(mMutex);
					mLog.push_back({from, data, dscp, kind});
					known = mHasPeer[from == 1 ? 1 : 0];
					dst = mPeer[from == 1 ? 1 : 0];
				}
				if (!known)
					continue;
				Action action = filter ? filter(from, data) : Action::Forward;
				if (action == Action::Drop)
					continue;
				int copies = 1 + (duplicate ? duplicate(from, data) : 0);
				// Forward from the socket that faces the destination peer
				int out = (from == 1) ? 0 : 1;
				for (int k = 0; k < copies; ++k)
					::sendto(mSocket[out], data.data(), data.size(), 0,
					         reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
			}
		}
	}

	int mSocket[2];
	sockaddr_in mPeer[2] = {};
	bool mHasPeer[2] = {false, false};
	std::mutex mMutex;
	vector<Datagram> mLog;
	std::atomic<bool> mStop = false;
	std::thread mThread;
};

// ---------------------------------------------------------------------------------------------
// Raw TCP sockets for byte-level WebSocket stories

class TcpClient {
public:
	explicit TcpClient(uint16_t port) {
		mSocket = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(port);
		if (::connect(mSocket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
			throw std::runtime_error("TcpClient: connect failed");
	}

	explicit TcpClient(int socket) : mSocket(socket) {}

	~TcpClient() { ::close(mSocket); }

	TcpClient(const TcpClient &) = delete;

	void send(const string &data) { send(vector<uint8_t>(data.begin(), data.end())); }

	void send(const vector<uint8_t> &data) {
		size_t sent = 0;
		while (sent < data.size()) {
			ssize_t n = ::send(mSocket, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
			if (n <= 0)
				return;
			sent += size_t(n);
		}
	}

	// Reads until the predicate holds, the peer closes or the timeout expires
	// Returns false if the connection was closed by the peer
	bool readUntil(std::function<bool(const vector<uint8_t> &)> done,
	               std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!done(mBuffer)) {
			auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
			    deadline - std::chrono::steady_clock::now());
			if (left.count() <= 0)
				return true;
			pollfd fd{mSocket, POLLIN, 0};
			if (::poll(&fd, 1, int(left.count())) <= 0)
				continue;
			uint8_t chunk[4096];
			ssize_t n = ::recv(mSocket, chunk, sizeof(chunk), 0);
			if (n <= 0) {
				mClosed = true;
				return false;
			}
			mBuffer.insert(mBuffer.end(), chunk, chunk + n);
		}
		return true;
	}

	// Reads the HTTP response head (up to the empty line) and removes it from the buffer
	std::optional<string> readHttpHead(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		static const string end = "\r\n\r\n";
		readUntil(
		    [](const vector<uint8_t> &b) {
			    return std::search(b.begin(), b.end(), end.begin(), end.end()) != b.end();
		    },
		    timeout);
		auto it = std::search(mBuffer.begin(), mBuffer.end(), end.begin(), end.end());
		if (it == mBuffer.end())
			return std::nullopt;
		string head(mBuffer.begin(), it + 4);
		mBuffer.erase(mBuffer.begin(), it + 4);
		return head;
	}

	// True if the peer closed the TCP connection within the timeout
	bool waitClosed(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		readUntil([](const vector<uint8_t> &) { return false; }, timeout);
		return mClosed;
	}

	vector<uint8_t> &buffer() { return mBuffer; }
	bool closed() const { return mClosed; }

private:
	int mSocket = -1;
	vector<uint8_t> mBuffer;
	bool mClosed = false;
};

class TcpServer {
public:
	TcpServer() {
		mSocket = ::socket(AF_INET, SOCK_STREAM, 0);
		int one = 1;
		::setsockopt(mSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		if (::bind(mSocket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 ||
		    ::listen(mSocket, 4) < 0)
			throw std::runtime_error("TcpServer: bind/listen failed");
	}

	~TcpServer() { ::close(mSocket); }

	uint16_t port() const {
		sockaddr_in addr{};
		socklen_t len = sizeof(addr);
		::getsockname(mSocket, reinterpret_cast<sockaddr *>(&addr), &len);
		return ntohs(addr.sin_port);
	}

	std::unique_ptr<TcpClient> accept(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
		pollfd fd{mSocket, POLLIN, 0};
		if (::poll(&fd, 1, int(timeout.count())) <= 0)
			return nullptr;
		int s = ::accept(mSocket, nullptr, nullptr);
		if (s < 0)
			return nullptr;
		return std::make_unique<TcpClient>(s);
	}

private:
	int mSocket = -1;
};

// WebSocket frame (RFC 6455 section 5.2)
struct WsFrame {
	bool fin = true;
	uint8_t rsv = 0; // RSV1-3 in the low 3 bits
	uint8_t opcode = 1;
	bool masked = false;
	vector<uint8_t> payload;
};

inline vector<uint8_t> encodeWsFrame(const WsFrame &f, uint32_t maskKey = 0x37fa213d) {
	vector<uint8_t> out;
	out.push_back(uint8_t((f.fin ? 0x80 : 0) | ((f.rsv & 0x7) << 4) | (f.opcode & 0x0F)));
	uint8_t maskBit = f.masked ? 0x80 : 0;
	size_t len = f.payload.size();
	if (len < 126) {
		out.push_back(uint8_t(maskBit | len));
	} else if (len < 65536) {
		out.push_back(uint8_t(maskBit | 126));
		out.push_back(uint8_t(len >> 8));
		out.push_back(uint8_t(len));
	} else {
		out.push_back(uint8_t(maskBit | 127));
		for (int i = 7; i >= 0; --i)
			out.push_back(uint8_t(uint64_t(len) >> (8 * i)));
	}
	uint8_t key[4] = {uint8_t(maskKey >> 24), uint8_t(maskKey >> 16), uint8_t(maskKey >> 8),
	                  uint8_t(maskKey)};
	if (f.masked)
		out.insert(out.end(), key, key + 4);
	for (size_t i = 0; i < len; ++i)
		out.push_back(f.masked ? uint8_t(f.payload[i] ^ key[i % 4]) : f.payload[i]);
	return out;
}

// Decodes one frame from the front of the buffer, removing it
inline std::optional<WsFrame> decodeWsFrame(vector<uint8_t> &b) {
	if (b.size() < 2)
		return std::nullopt;
	WsFrame f;
	f.fin = (b[0] & 0x80) != 0;
	f.rsv = (b[0] >> 4) & 0x7;
	f.opcode = b[0] & 0x0F;
	f.masked = (b[1] & 0x80) != 0;
	size_t len = b[1] & 0x7F;
	size_t pos = 2;
	if (len == 126) {
		if (b.size() < 4)
			return std::nullopt;
		len = be16(&b[2]);
		pos = 4;
	} else if (len == 127) {
		if (b.size() < 10)
			return std::nullopt;
		len = 0;
		for (int i = 0; i < 8; ++i)
			len = (len << 8) | b[2 + i];
		pos = 10;
	}
	uint8_t key[4] = {0, 0, 0, 0};
	if (f.masked) {
		if (b.size() < pos + 4)
			return std::nullopt;
		std::memcpy(key, &b[pos], 4);
		pos += 4;
	}
	if (b.size() < pos + len)
		return std::nullopt;
	f.payload.assign(b.begin() + pos, b.begin() + pos + len);
	if (f.masked)
		for (size_t i = 0; i < len; ++i)
			f.payload[i] ^= key[i % 4];
	b.erase(b.begin(), b.begin() + pos + len);
	return f;
}

inline bool hasCompleteWsFrame(const vector<uint8_t> &b) {
	vector<uint8_t> copy = b;
	return decodeWsFrame(copy).has_value();
}

inline vector<uint8_t> toBytes(const string &s) { return vector<uint8_t>(s.begin(), s.end()); }

// SHA-1 (RFC 3174) and base64, to compute Sec-WebSocket-Accept independently of the library
inline vector<uint8_t> sha1(const string &message) {
	uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
	vector<uint8_t> m(message.begin(), message.end());
	uint64_t bits = uint64_t(m.size()) * 8;
	m.push_back(0x80);
	while (m.size() % 64 != 56)
		m.push_back(0);
	for (int i = 7; i >= 0; --i)
		m.push_back(uint8_t(bits >> (8 * i)));
	auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
	for (size_t chunk = 0; chunk < m.size(); chunk += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; ++i)
			w[i] = be32(&m[chunk + 4 * i]);
		for (int i = 16; i < 80; ++i)
			w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; ++i) {
			uint32_t f, k;
			if (i < 20) {
				f = (b & c) | (~b & d);
				k = 0x5A827999;
			} else if (i < 40) {
				f = b ^ c ^ d;
				k = 0x6ED9EBA1;
			} else if (i < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8F1BBCDC;
			} else {
				f = b ^ c ^ d;
				k = 0xCA62C1D6;
			}
			uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol(b, 30);
			b = a;
			a = t;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
	}
	vector<uint8_t> out;
	for (uint32_t v : h)
		for (int i = 3; i >= 0; --i)
			out.push_back(uint8_t(v >> (8 * i)));
	return out;
}

// SHA-256 (FIPS 180-4), to compute certificate fingerprints independently of the TLS backend
inline vector<uint8_t> sha256(const vector<uint8_t> &message) {
	static const uint32_t k[64] = {
	    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
	    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
	    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
	    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
	    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
	    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	    0xc67178f2};
	uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	                 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	vector<uint8_t> m = message;
	uint64_t bits = uint64_t(m.size()) * 8;
	m.push_back(0x80);
	while (m.size() % 64 != 56)
		m.push_back(0);
	for (int i = 7; i >= 0; --i)
		m.push_back(uint8_t(bits >> (8 * i)));
	auto ror = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
	for (size_t chunk = 0; chunk < m.size(); chunk += 64) {
		uint32_t w[64];
		for (int i = 0; i < 16; ++i)
			w[i] = be32(&m[chunk + 4 * i]);
		for (int i = 16; i < 64; ++i) {
			uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; ++i) {
			uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
			uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
			hh = g;
			g = f;
			f = e;
			e = d + t1;
			d = c;
			c = b;
			b = a;
			a = t1 + t2;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
		h[5] += f;
		h[6] += g;
		h[7] += hh;
	}
	vector<uint8_t> out;
	for (uint32_t v : h)
		for (int i = 3; i >= 0; --i)
			out.push_back(uint8_t(v >> (8 * i)));
	return out;
}

// Decodes base64, ignoring whitespace and padding
inline vector<uint8_t> unbase64(const string &text) {
	static const string table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	vector<uint8_t> out;
	uint32_t buffer = 0;
	int bits = 0;
	for (char ch : text) {
		auto pos = table.find(ch);
		if (pos == string::npos)
			continue;
		buffer = (buffer << 6) | uint32_t(pos);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(uint8_t(buffer >> bits));
		}
	}
	return out;
}

inline string base64(const vector<uint8_t> &data) {
	static const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	string out;
	size_t i = 0;
	for (; i + 2 < data.size(); i += 3) {
		uint32_t v = uint32_t(data[i]) << 16 | uint32_t(data[i + 1]) << 8 | data[i + 2];
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += table[(v >> 6) & 63];
		out += table[v & 63];
	}
	if (i + 1 == data.size()) {
		uint32_t v = uint32_t(data[i]) << 16;
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += "==";
	} else if (i + 2 == data.size()) {
		uint32_t v = uint32_t(data[i]) << 16 | uint32_t(data[i + 1]) << 8;
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += table[(v >> 6) & 63];
		out += '=';
	}
	return out;
}

inline string WsAccept(const string &key) {
	return base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

#endif // STORY_HAVE_SOCKETS

inline void requireSockets() {
#if !STORY_HAVE_SOCKETS
	throw Skip("raw sockets are not available on this platform");
#endif
}

} // namespace story
