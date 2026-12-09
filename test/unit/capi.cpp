/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtc.h"
#include "rtc/rtc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if RTC_ENABLE_MEDIA
// Defined with external linkage in src/capi.cpp but not declared in rtc.h
void setSSRC(rtc::Description::Media *description, uint32_t ssrc, const char *_name,
             const char *_msid, const char *_trackID);
#endif

using namespace rtc;
using namespace std::chrono_literals;

namespace {

bool waitFor(const std::function<bool()> &predicate, std::chrono::milliseconds timeout = 10s) {
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > deadline)
			return false;
		std::this_thread::sleep_for(5ms);
	}
	return true;
}

bool contains(const string &haystack, const string &needle) {
	return haystack.find(needle) != string::npos;
}

rtcConfiguration loopbackConfiguration() {
	rtcConfiguration config;
	std::memset(&config, 0, sizeof(config));
	config.bindAddress = "127.0.0.1";
	return config;
}

int createPeerConnection(bool disableAutoNegotiation = false) {
	auto config = loopbackConfiguration();
	config.disableAutoNegotiation = disableAutoNegotiation;
	return rtcCreatePeerConnection(&config);
}

using Getter = std::function<int(char *, int)>;

// Reads a string through the C API buffer contract
string readString(const Getter &get) {
	int size = get(nullptr, 0);
	if (size <= 0)
		return "<error " + std::to_string(size) + ">";
	std::vector<char> buffer(size_t(size), 'x');
	int ret = get(buffer.data(), size);
	if (ret != size)
		return "<error " + std::to_string(ret) + ">";
	return string(buffer.data());
}

// Checks the full buffer contract of a string getter: NULL buffer returns the size including the
// terminating NUL, a buffer one byte too small fails, negative sizes fail and an exact-size heap
// buffer (ASan checked) receives the string and the terminating NUL without overrun
void checkBufferContract(const Getter &get, const string &expected) {
	const int size = get(nullptr, 0);
	CHECK_EQ(size, int(expected.size() + 1));
	CHECK_EQ(get(nullptr, -1), size);

	std::vector<char> small(expected.size() + 1, 'x');
	CHECK_EQ(get(small.data(), size - 1), RTC_ERR_TOO_SMALL);
	CHECK_EQ(small[0], 'x');
	CHECK_EQ(get(small.data(), 0), RTC_ERR_TOO_SMALL);
	CHECK_EQ(get(small.data(), -1), RTC_ERR_TOO_SMALL);
	CHECK_EQ(get(small.data(), INT_MIN), RTC_ERR_TOO_SMALL);

	auto *exact = new char[size_t(size)];
	CHECK_EQ(get(exact, size), size);
	CHECK_EQ(string(exact), expected);
	CHECK_EQ(exact[size - 1], '\0');
	delete[] exact;

	std::vector<char> large(size_t(size) + 16, 'x');
	CHECK_EQ(get(large.data(), INT_MAX), size);
	CHECK_EQ(string(large.data()), expected);
	CHECK_EQ(large[size_t(size)], 'x');
}

// Callback context shared by both sides of a loopback connection
struct Side {
	int pc = 0;
	Side *remote = nullptr;
	std::atomic<int> state{-1};
	std::atomic<int> iceState{-1};
	std::atomic<int> gatheringState{-1};
	std::atomic<int> signalingState{-1};
	std::atomic<int> descriptions{0};
	std::atomic<int> candidates{0};
	std::atomic<int> dataChannel{0};
	std::atomic<int> lastTrack{0};
	std::atomic<int> opened{0};
	std::atomic<int> closed{0};
	std::atomic<int> errors{0};
	std::atomic<int> bufferedAmountLow{0};
	std::atomic<int> available{0};
	std::atomic<int> frames{0};
	std::atomic<int> intercepted{0};
	std::atomic<uint32_t> frameTimestamp{0};
	std::mutex mutex;
	std::vector<std::pair<int, string>> messages; // (id, "t:text" or "b:binary")
	std::vector<int> tracks;                      // remote tracks announced by onTrack

	int track(const string &mid) {
		std::lock_guard lock(mutex);
		for (int tr : tracks) {
			char buffer[64];
			if (rtcGetTrackMid(tr, buffer, sizeof(buffer)) > 0 && mid == buffer)
				return tr;
		}
		return 0;
	}

	std::vector<std::pair<int, string>> received() {
		std::lock_guard lock(mutex);
		return messages;
	}

	bool hasMessage(int id, const string &message) {
		std::lock_guard lock(mutex);
		return std::find(messages.begin(), messages.end(), std::make_pair(id, message)) !=
		       messages.end();
	}
};

Side *side(void *ptr) { return static_cast<Side *>(ptr); }

void onDescription(int, const char *sdp, const char *type, void *ptr) {
	side(ptr)->descriptions++;
	if (side(ptr)->remote)
		rtcSetRemoteDescription(side(ptr)->remote->pc, sdp, type);
}

void onCandidate(int, const char *cand, const char *mid, void *ptr) {
	side(ptr)->candidates++;
	if (side(ptr)->remote)
		rtcAddRemoteCandidate(side(ptr)->remote->pc, cand, mid);
}

void onState(int, rtcState state, void *ptr) { side(ptr)->state = int(state); }
void onIceState(int, rtcIceState state, void *ptr) { side(ptr)->iceState = int(state); }
void onGatheringState(int, rtcGatheringState state, void *ptr) {
	side(ptr)->gatheringState = int(state);
}
void onSignalingState(int, rtcSignalingState state, void *ptr) {
	side(ptr)->signalingState = int(state);
}

void onOpen(int, void *ptr) { side(ptr)->opened++; }
void onClosed(int, void *ptr) { side(ptr)->closed++; }
void onError(int, const char *, void *ptr) { side(ptr)->errors++; }
void onBufferedAmountLow(int, void *ptr) { side(ptr)->bufferedAmountLow++; }
void onAvailable(int, void *ptr) { side(ptr)->available++; }

void onMessage(int id, const char *message, int size, void *ptr) {
	string entry = size < 0 ? "t:" + string(message) : "b:" + string(message, size_t(size));
	std::lock_guard lock(side(ptr)->mutex);
	side(ptr)->messages.emplace_back(id, std::move(entry));
}

void onDataChannel(int, int dc, void *ptr) {
	rtcSetMessageCallback(dc, onMessage);
	rtcSetOpenCallback(dc, onOpen);
	rtcSetClosedCallback(dc, onClosed);
	side(ptr)->dataChannel = dc;
}

void onFrame(int, const char *, int size, const rtcFrameInfo *info, void *ptr) {
	if (size > 0 && info)
		side(ptr)->frameTimestamp = info->timestamp;
	side(ptr)->frames++;
}

void onTrack(int, int tr, void *ptr) {
	rtcSetMessageCallback(tr, onMessage);
	rtcSetOpenCallback(tr, onOpen);
	{
		std::lock_guard lock(side(ptr)->mutex);
		side(ptr)->tracks.push_back(tr);
	}
	side(ptr)->lastTrack = tr;
}

void *onIntercept(int, const char *message, int, void *ptr) {
	side(ptr)->intercepted++;
	return const_cast<char *>(message); // forward the message unchanged
}

void installCallbacks(Side &s) {
	rtcSetUserPointer(s.pc, &s);
	rtcSetLocalDescriptionCallback(s.pc, onDescription);
	rtcSetLocalCandidateCallback(s.pc, onCandidate);
	rtcSetStateChangeCallback(s.pc, onState);
	rtcSetIceStateChangeCallback(s.pc, onIceState);
	rtcSetGatheringStateChangeCallback(s.pc, onGatheringState);
	rtcSetSignalingStateChangeCallback(s.pc, onSignalingState);
	rtcSetDataChannelCallback(s.pc, onDataChannel);
	rtcSetTrackCallback(s.pc, onTrack);
}

// Builds a minimal RTP packet
string rtpPacket(uint8_t payloadType, uint16_t sequence, uint32_t timestamp, uint32_t ssrc,
                 const string &payload, bool marker = true) {
	string packet(12, '\0');
	packet[0] = char(0x80);
	packet[1] = char((marker ? 0x80 : 0x00) | payloadType);
	packet[2] = char(sequence >> 8);
	packet[3] = char(sequence & 0xFF);
	for (int i = 0; i < 4; ++i) {
		packet[4 + i] = char((timestamp >> (24 - 8 * i)) & 0xFF);
		packet[8 + i] = char((ssrc >> (24 - 8 * i)) & 0xFF);
	}
	return packet + payload;
}

#if RTC_ENABLE_MEDIA
rtcTrackInit videoTrackInit(const char *mid, uint32_t ssrc) {
	rtcTrackInit init;
	std::memset(&init, 0, sizeof(init));
	init.direction = RTC_DIRECTION_SENDRECV;
	init.codec = RTC_CODEC_H264;
	init.payloadType = 96;
	init.ssrc = ssrc;
	init.mid = mid;
	init.name = "video-cname";
	init.msid = "stream1";
	init.trackId = "track1";
	return init;
}
#endif

// Shared loopback connection: pc a offers one data channel and (with media) two video tracks,
// pc b answers. Created once on first use and reused by the tests exercising live paths.
struct Loopback {
	Side a;
	Side b;
	int dcA = 0;
	int trA = 0;      // raw RTP track "video"
	int trFrameA = 0; // track "frames", depacketized with H264 on side b
	int dcB = 0;      // remote end of dcA
	bool connected = false;
};

Loopback *gLoopback = nullptr;

Loopback &loopback() {
	static Loopback *instance = gLoopback = [] {
		auto *l = new Loopback(); // never deleted, callbacks may still reference it
		l->a.pc = createPeerConnection();
		l->b.pc = createPeerConnection();
		l->a.remote = &l->b;
		l->b.remote = &l->a;
		installCallbacks(l->a);
		installCallbacks(l->b);

#if RTC_ENABLE_MEDIA
		auto video = videoTrackInit("video", 42);
		l->trA = rtcAddTrackEx(l->a.pc, &video);
		auto frames = videoTrackInit("frames", 43);
		frames.payloadType = 97;
		l->trFrameA = rtcAddTrackEx(l->a.pc, &frames);
		rtcSetOpenCallback(l->trA, onOpen);
		rtcSetOpenCallback(l->trFrameA, onOpen);
#endif
		l->dcA = rtcCreateDataChannel(l->a.pc, "loop");
		rtcSetOpenCallback(l->dcA, onOpen);
		rtcSetClosedCallback(l->dcA, onClosed);
		rtcSetMessageCallback(l->dcA, onMessage);

		l->connected = waitFor([l] {
			return l->a.state == RTC_CONNECTED && l->b.state == RTC_CONNECTED &&
			       l->b.dataChannel != 0 && rtcIsOpen(l->dcA) && rtcIsOpen(l->b.dataChannel)
#if RTC_ENABLE_MEDIA
			       && rtcIsOpen(l->trA) && rtcIsOpen(l->trFrameA)
#endif
			    ;
		});
		l->dcB = l->b.dataChannel;
		return l;
	}();
	if (!instance->connected)
		FAIL("loopback connection failed");
	return *instance;
}

std::atomic<int> logCount{0};
std::atomic<int> logErrorCount{0};

void onLog(rtcLogLevel level, const char *message) {
	logCount++;
	if (level == RTC_LOG_ERROR && message && std::strlen(message) > 0)
		logErrorCount++;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Log and user pointer

TEST(capi, rtcInitLogger) {
	rtcInitLogger(RTC_LOG_ERROR, onLog);
	const int before = logErrorCount;
	CHECK_EQ(rtcClosePeerConnection(-12345), RTC_ERR_INVALID); // logs an error
	CHECK_GT(logErrorCount.load(), before);

	// Raising the threshold silences errors
	rtcInitLogger(RTC_LOG_FATAL, onLog);
	const int silenced = logCount;
	CHECK_EQ(rtcClosePeerConnection(-12345), RTC_ERR_INVALID);
	CHECK_EQ(logCount.load(), silenced);

	// NULL callback after an appender exists resets it; keep the rest of the suite quiet
	rtcInitLogger(RTC_LOG_NONE, nullptr);
	CHECK_EQ(rtcClosePeerConnection(-12345), RTC_ERR_INVALID);
	CHECK_EQ(logCount.load(), silenced);
}

TEST(capi, rtcSetUserPointer) {
	int pc = createPeerConnection();
	CHECK_GT(pc, 0);
	CHECK(rtcGetUserPointer(pc) == nullptr);
	int value = 0;
	rtcSetUserPointer(pc, &value);
	CHECK(rtcGetUserPointer(pc) == &value);
	rtcSetUserPointer(pc, nullptr);
	CHECK(rtcGetUserPointer(pc) == nullptr);
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
	CHECK(rtcGetUserPointer(pc) == nullptr);
}

TEST(capi, rtcSetUserPointer_unknownId) {
	// Current behavior: setting a pointer on an id that does not exist stores it anyway
	int value = 0;
	rtcSetUserPointer(INT_MAX, &value);
	CHECK(rtcGetUserPointer(INT_MAX) == &value);
	rtcSetUserPointer(INT_MAX, nullptr);
}

TEST(capi, rtcGetUserPointer) {
	CHECK(rtcGetUserPointer(0) == nullptr);
	CHECK(rtcGetUserPointer(-1) == nullptr);
	CHECK(rtcGetUserPointer(INT_MIN) == nullptr);
	CHECK(rtcGetUserPointer(987654321) == nullptr);
}

TEST(capi, rtcGetUserPointer_inheritedByDataChannel) {
	int pc = createPeerConnection(true);
	int value = 0;
	rtcSetUserPointer(pc, &value);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_GT(dc, 0);
	CHECK(rtcGetUserPointer(dc) == &value);
	CHECK_EQ(rtcDeleteDataChannel(dc), RTC_ERR_SUCCESS);
	CHECK(rtcGetUserPointer(dc) == nullptr);
	rtcDeletePeerConnection(pc);
}

// ---------------------------------------------------------------------------------------------
// PeerConnection

TEST(capi, rtcCreatePeerConnection) {
	rtcConfiguration config;
	std::memset(&config, 0, sizeof(config));
	int pc1 = rtcCreatePeerConnection(&config);
	int pc2 = rtcCreatePeerConnection(&config);
	CHECK_GT(pc1, 0);
	CHECK_GT(pc2, pc1); // ids are allocated monotonically
	CHECK_EQ(rtcDeletePeerConnection(pc1), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeletePeerConnection(pc2), RTC_ERR_SUCCESS);
}

TEST(capi, rtcCreatePeerConnection_allFields) {
	const char *servers[] = {"stun:127.0.0.1:3478", "turn:user:pass@127.0.0.1:3478"};
	auto config = loopbackConfiguration();
	config.iceServers = servers;
	config.iceServersCount = 2;
	config.proxyServer = "http://127.0.0.1:8080";
	config.certificateType = RTC_CERTIFICATE_RSA;
	config.iceTransportPolicy = RTC_TRANSPORT_POLICY_ALL;
	config.enableIceTcp = true;
	config.enableIceUdpMux = true;
	config.forceMediaTransport = true;
	config.portRangeBegin = 40000;
	config.portRangeEnd = 40100;
	config.mtu = 1200;
	config.maxMessageSize = 1000;
	config.disableFingerprintVerification = true;
	config.disableAutoNegotiation = true;
	int pc = rtcCreatePeerConnection(&config);
	CHECK_GT(pc, 0);
	int dc = rtcCreateDataChannel(pc, "x");
	char sdp[8192];
	CHECK_GT(rtcCreateOffer(pc, sdp, sizeof(sdp)), 0);
	CHECK(contains(sdp, "a=max-message-size:1000"));
	rtcDelete(dc);
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
}

TEST(capi, rtcCreatePeerConnection_certificateFiles) {
	// Non-existent PEM files: the peer connection is created, certificate loading is lazy
	auto config = loopbackConfiguration();
	config.certificatePemFile = "/nonexistent/cert.pem";
	config.keyPemFile = "/nonexistent/key.pem";
	config.keyPemPass = "secret";
	int pc = rtcCreatePeerConnection(&config);
	if (pc > 0)
		CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
	else
		CHECK(pc == RTC_ERR_INVALID || pc == RTC_ERR_FAILURE);
}

TEST(capi, rtcCreatePeerConnection_invalidIceServer) {
	const char *servers[] = {"bogus-scheme://nothing"};
	auto config = loopbackConfiguration();
	config.iceServers = servers;
	config.iceServersCount = 1;
	CHECK_EQ(rtcCreatePeerConnection(&config), RTC_ERR_INVALID);
}

TEST(capi, rtcCreatePeerConnection_nullIceServerEntry) {
	const char *servers[] = {nullptr};
	auto config = loopbackConfiguration();
	config.iceServers = servers;
	config.iceServersCount = 1;
	int pc = rtcCreatePeerConnection(&config);
	CHECK_LT(pc, 0); // std::string(nullptr) throws, mapped to an error code
}

TEST(capi, rtcCreatePeerConnection_negativeCounts) {
	auto config = loopbackConfiguration();
	config.iceServers = nullptr;
	config.iceServersCount = -5;
	config.mtu = -1;
	int pc = rtcCreatePeerConnection(&config);
	CHECK_GT(pc, 0);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG: rtcCreatePeerConnection(NULL) dereferences the NULL config (segfault)
TEST(capi, rtcCreatePeerConnection_nullConfig) {
	CHECK_EQ(rtcCreatePeerConnection(nullptr), RTC_ERR_INVALID);
}
#endif

#if 0 // BUG: negative maxMessageSize (documented "<= 0 means default") is cast to size_t
TEST(capi, rtcCreatePeerConnection_negativeMaxMessageSize) {
	auto config = loopbackConfiguration();
	config.maxMessageSize = -1;
	config.disableAutoNegotiation = true;
	int pc = rtcCreatePeerConnection(&config);
	CHECK_GT(pc, 0);
	rtcCreateDataChannel(pc, "x");
	char sdp[8192];
	CHECK_GT(rtcCreateOffer(pc, sdp, sizeof(sdp)), 0);
	CHECK(contains(sdp, "a=max-message-size:262144")); // got 18446744073709551615
	rtcDeletePeerConnection(pc);
}
#endif

TEST(capi, rtcClosePeerConnection) {
	static Side s;
	s.pc = createPeerConnection();
	s.state = -1;
	rtcSetUserPointer(s.pc, &s);
	CHECK_EQ(rtcSetStateChangeCallback(s.pc, onState), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcClosePeerConnection(s.pc), RTC_ERR_SUCCESS);
	CHECK(waitFor([] { return s.state == RTC_CLOSED; }));
	CHECK_EQ(rtcClosePeerConnection(s.pc), RTC_ERR_SUCCESS); // idempotent
	// Still registered after close: getters work until deleted
	CHECK_EQ(rtcGetLocalDescription(s.pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcDeletePeerConnection(s.pc), RTC_ERR_SUCCESS);
}

TEST(capi, rtcClosePeerConnection_invalidId) {
	CHECK_EQ(rtcClosePeerConnection(0), RTC_ERR_INVALID);
	CHECK_EQ(rtcClosePeerConnection(-1), RTC_ERR_INVALID);
	CHECK_EQ(rtcClosePeerConnection(INT_MAX), RTC_ERR_INVALID);
}

TEST(capi, rtcDeletePeerConnection) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "orphan");
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_INVALID);
	CHECK_EQ(rtcClosePeerConnection(pc), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateDataChannel(pc, "x"), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetLocalDescription(pc, nullptr, 0), RTC_ERR_INVALID);
	// The data channel stays registered until deleted explicitly. Current behavior: an unassigned
	// (never negotiated) data channel is not closed when its peer connection is closed.
	CHECK(!rtcIsOpen(dc));
	CHECK_EQ(readString([dc](char *b, int s) { return rtcGetDataChannelLabel(dc, b, s); }),
	         string("orphan"));
	CHECK_EQ(rtcDeleteDataChannel(dc), RTC_ERR_SUCCESS);
}

TEST(capi, rtcDeletePeerConnection_wrongKind) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcDeletePeerConnection(dc), RTC_ERR_INVALID);
	CHECK_EQ(rtcDeleteDataChannel(dc), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
}

TEST(capi, rtcDeletePeerConnection_whileConnecting) {
	// Delete both sides while gathering/connecting callbacks are in flight on other threads
	static Side x[2];
	for (int round = 0; round < 3; ++round) {
		for (int i = 0; i < 2; ++i) {
			x[i].pc = createPeerConnection();
			x[i].remote = &x[1 - i];
		}
		installCallbacks(x[0]);
		installCallbacks(x[1]);
		int dc = rtcCreateDataChannel(x[0].pc, "race");
		CHECK_GT(dc, 0);
		std::this_thread::sleep_for(std::chrono::milliseconds(round * 10));
		CHECK_EQ(rtcDeletePeerConnection(x[0].pc), RTC_ERR_SUCCESS);
		CHECK_EQ(rtcDeletePeerConnection(x[1].pc), RTC_ERR_SUCCESS);
		CHECK_EQ(rtcDelete(dc), RTC_ERR_SUCCESS);
		if (int remoteDc = x[1].dataChannel.exchange(0))
			rtcDelete(remoteDc);
	}
}

// ---------------------------------------------------------------------------------------------
// Callback setters (firing is covered by the loopback tests below)

namespace {

template <typename Setter, typename Callback>
void checkPeerConnectionCallbackSetter(Setter setter, Callback cb) {
	int pc = createPeerConnection(true);
	CHECK_EQ(setter(pc, cb), RTC_ERR_SUCCESS);
	CHECK_EQ(setter(pc, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(setter(-1, cb), RTC_ERR_INVALID);
	int dc = rtcCreateDataChannel(pc, "kind");
	CHECK_EQ(setter(dc, cb), RTC_ERR_INVALID); // a data channel is not a peer connection
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
	CHECK_EQ(setter(pc, cb), RTC_ERR_INVALID); // after delete
}

} // namespace

TEST(capi, rtcSetLocalDescriptionCallback) {
	checkPeerConnectionCallbackSetter(rtcSetLocalDescriptionCallback, onDescription);
	Loopback &l = loopback();
	CHECK_GT(l.a.descriptions.load(), 0);
	CHECK_GT(l.b.descriptions.load(), 0);
}

TEST(capi, rtcSetLocalCandidateCallback) {
	checkPeerConnectionCallbackSetter(rtcSetLocalCandidateCallback, onCandidate);
	Loopback &l = loopback();
	CHECK_GT(l.a.candidates.load(), 0);
	CHECK_GT(l.b.candidates.load(), 0);
}

TEST(capi, rtcSetStateChangeCallback) {
	checkPeerConnectionCallbackSetter(rtcSetStateChangeCallback, onState);
	Loopback &l = loopback();
	CHECK_EQ(l.a.state.load(), int(RTC_CONNECTED));
	CHECK_EQ(l.b.state.load(), int(RTC_CONNECTED));
}

TEST(capi, rtcSetIceStateChangeCallback) {
	checkPeerConnectionCallbackSetter(rtcSetIceStateChangeCallback, onIceState);
	Loopback &l = loopback();
	CHECK(waitFor([&] {
		return l.a.iceState >= RTC_ICE_CONNECTED && l.a.iceState <= RTC_ICE_COMPLETED &&
		       l.b.iceState >= RTC_ICE_CONNECTED && l.b.iceState <= RTC_ICE_COMPLETED;
	}));
}

TEST(capi, rtcSetGatheringStateChangeCallback) {
	checkPeerConnectionCallbackSetter(rtcSetGatheringStateChangeCallback, onGatheringState);
	Loopback &l = loopback();
	CHECK(waitFor([&] {
		return l.a.gatheringState == RTC_GATHERING_COMPLETE &&
		       l.b.gatheringState == RTC_GATHERING_COMPLETE;
	}));
}

TEST(capi, rtcSetSignalingStateChangeCallback) {
	checkPeerConnectionCallbackSetter(rtcSetSignalingStateChangeCallback, onSignalingState);
	Loopback &l = loopback();
	CHECK_EQ(l.a.signalingState.load(), int(RTC_SIGNALING_STABLE));
	CHECK_EQ(l.b.signalingState.load(), int(RTC_SIGNALING_STABLE));
}

TEST(capi, rtcSetDataChannelCallback) {
	checkPeerConnectionCallbackSetter(rtcSetDataChannelCallback, onDataChannel);
	Loopback &l = loopback();
	int dc = l.dcB;
	CHECK_GT(dc, 0);
	CHECK(rtcGetUserPointer(dc) == &l.b); // inherited from the peer connection
	CHECK_EQ(readString([dc](char *b, int s) { return rtcGetDataChannelLabel(dc, b, s); }),
	         string("loop"));
}

TEST(capi, rtcSetTrackCallback) {
	checkPeerConnectionCallbackSetter(rtcSetTrackCallback, onTrack);
#if RTC_ENABLE_MEDIA
	Loopback &l = loopback();
	int tr = l.b.lastTrack; // last remote track announced
	CHECK_GT(tr, 0);
	CHECK(rtcGetUserPointer(tr) == &l.b);
#endif
}

// ---------------------------------------------------------------------------------------------
// Signaling

TEST(capi, rtcSetLocalDescription) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK(rtcIsNegotiationNeeded(pc));
	CHECK_EQ(rtcSetLocalDescription(pc, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(readString([pc](char *b, int s) { return rtcGetLocalDescriptionType(pc, b, s); }),
	         string("offer"));
	CHECK(!rtcIsNegotiationNeeded(pc));
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetLocalDescription_unknownTypeIsUnspec) {
	int pc = createPeerConnection(true);
	rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSetLocalDescription(pc, "bogus"), RTC_ERR_SUCCESS);
	CHECK_EQ(readString([pc](char *b, int s) { return rtcGetLocalDescriptionType(pc, b, s); }),
	         string("offer"));
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetLocalDescription_answerWithoutOffer) {
	int pc = createPeerConnection(true);
	int ret = rtcSetLocalDescription(pc, "answer");
	CHECK(ret == RTC_ERR_FAILURE || ret == RTC_ERR_INVALID);
	CHECK_EQ(rtcGetLocalDescription(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetLocalDescription_invalidId) {
	CHECK_EQ(rtcSetLocalDescription(-1, "offer"), RTC_ERR_INVALID);
}

TEST(capi, rtcSetLocalDescription_nothingToNegotiate) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcSetLocalDescription(pc, "offer"), RTC_ERR_FAILURE);
	CHECK_EQ(rtcSetLocalDescription(pc, "rollback"), RTC_ERR_SUCCESS);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetLocalDescriptionEx) {
	int pc = createPeerConnection(true);
	rtcCreateDataChannel(pc, "x");
	rtcLocalDescriptionInit init = {"ufragABCD", "passwordpasswordpassword"};
	CHECK_EQ(rtcSetLocalDescriptionEx(pc, "offer", &init), RTC_ERR_SUCCESS);
	string sdp = readString([pc](char *b, int s) { return rtcGetLocalDescription(pc, b, s); });
	CHECK(contains(sdp, "a=ice-ufrag:ufragABCD"));
	CHECK(contains(sdp, "a=ice-pwd:passwordpasswordpassword"));
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetLocalDescriptionEx_nullInit) {
	int pc = createPeerConnection(true);
	rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSetLocalDescriptionEx(pc, nullptr, nullptr), RTC_ERR_SUCCESS);
	rtcLocalDescriptionInit partial = {"onlyufrag", nullptr}; // ignored without pwd
	int pc2 = createPeerConnection(true);
	rtcCreateDataChannel(pc2, "x");
	CHECK_EQ(rtcSetLocalDescriptionEx(pc2, "offer", &partial), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetLocalDescriptionEx(-1, "offer", &partial), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
	rtcDeletePeerConnection(pc2);
}

TEST(capi, rtcSetRemoteDescription) {
	int offerer = createPeerConnection(true);
	int answerer = createPeerConnection(true);
	int dc = rtcCreateDataChannel(offerer, "x");
	CHECK_EQ(rtcSetLocalDescription(offerer, "offer"), RTC_ERR_SUCCESS);
	string offer =
	    readString([offerer](char *b, int s) { return rtcGetLocalDescription(offerer, b, s); });
	CHECK_EQ(rtcSetRemoteDescription(answerer, offer.c_str(), "offer"), RTC_ERR_SUCCESS);
	checkBufferContract(
	    [answerer](char *b, int s) { return rtcGetRemoteDescriptionType(answerer, b, s); },
	    "offer");
	CHECK_EQ(rtcSetLocalDescription(answerer, nullptr), RTC_ERR_SUCCESS);
	string answer =
	    readString([answerer](char *b, int s) { return rtcGetLocalDescription(answerer, b, s); });
	CHECK(contains(answer, "a=setup:"));
	CHECK_EQ(rtcSetRemoteDescription(offerer, answer.c_str(), "answer"), RTC_ERR_SUCCESS);
	checkBufferContract(
	    [offerer](char *b, int s) { return rtcGetRemoteDescriptionType(offerer, b, s); }, "answer");
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(offerer);
	rtcDeletePeerConnection(answerer);
}

TEST(capi, rtcSetRemoteDescription_invalid) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcSetRemoteDescription(pc, nullptr, "offer"), RTC_ERR_INVALID);
	CHECK_EQ(rtcSetRemoteDescription(-1, "v=0", "offer"), RTC_ERR_INVALID);
	CHECK_LT(rtcSetRemoteDescription(pc, "", "offer"), 0);
	CHECK_LT(rtcSetRemoteDescription(pc, "garbage\r\nnot sdp", nullptr), 0);
	CHECK_LT(rtcSetRemoteDescription(
	             pc, "v=0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n", "answer"),
	         0);
	CHECK_EQ(rtcGetRemoteDescription(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcAddRemoteCandidate) {
	int offerer = createPeerConnection(true);
	int answerer = createPeerConnection(true);
	int dc = rtcCreateDataChannel(offerer, "x");
	rtcSetLocalDescription(offerer, "offer");
	string offer =
	    readString([offerer](char *b, int s) { return rtcGetLocalDescription(offerer, b, s); });
	CHECK_EQ(rtcSetRemoteDescription(answerer, offer.c_str(), "offer"), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcAddRemoteCandidate(answerer,
	                               "a=candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host", "0"),
	         RTC_ERR_SUCCESS);
	CHECK_EQ(rtcAddRemoteCandidate(
	             answerer, "candidate:2 1 UDP 2122317823 127.0.0.1 40001 typ host", nullptr),
	         RTC_ERR_SUCCESS);
	CHECK_EQ(rtcAddRemoteCandidate(answerer, nullptr, "0"), RTC_ERR_INVALID);
	CHECK_LT(rtcAddRemoteCandidate(answerer, "not a candidate", "0"), 0);
	CHECK_EQ(rtcAddRemoteCandidate(-1, "candidate:1 1 UDP 1 127.0.0.1 1 typ host", "0"),
	         RTC_ERR_INVALID);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(offerer);
	rtcDeletePeerConnection(answerer);
}

TEST(capi, rtcAddRemoteCandidate_withoutRemoteDescription) {
	int pc = createPeerConnection(true);
	CHECK_EQ(
	    rtcAddRemoteCandidate(pc, "candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host", "0"),
	    RTC_ERR_FAILURE);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetLocalDescription) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetLocalDescription(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	int dc = rtcCreateDataChannel(pc, "x");
	rtcSetLocalDescription(pc, "offer");
	string sdp = readString([pc](char *b, int s) { return rtcGetLocalDescription(pc, b, s); });
	CHECK(contains(sdp, "v=0"));
	CHECK(contains(sdp, "m=application"));
	checkBufferContract([pc](char *b, int s) { return rtcGetLocalDescription(pc, b, s); }, sdp);
	CHECK_EQ(rtcGetLocalDescription(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetRemoteDescription) {
	int offerer = createPeerConnection(true);
	int answerer = createPeerConnection(true);
	CHECK_EQ(rtcGetRemoteDescription(answerer, nullptr, 0), RTC_ERR_NOT_AVAIL);
	int dc = rtcCreateDataChannel(offerer, "x");
	rtcSetLocalDescription(offerer, "offer");
	string offer =
	    readString([offerer](char *b, int s) { return rtcGetLocalDescription(offerer, b, s); });
	rtcSetRemoteDescription(answerer, offer.c_str(), "offer");
	string remote =
	    readString([answerer](char *b, int s) { return rtcGetRemoteDescription(answerer, b, s); });
	CHECK(contains(remote, "m=application"));
	checkBufferContract(
	    [answerer](char *b, int s) { return rtcGetRemoteDescription(answerer, b, s); }, remote);
	CHECK_EQ(rtcGetRemoteDescription(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(offerer);
	rtcDeletePeerConnection(answerer);
}

TEST(capi, rtcGetLocalDescriptionType) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetLocalDescriptionType(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	rtcCreateDataChannel(pc, "x");
	rtcSetLocalDescription(pc, "offer");
	checkBufferContract([pc](char *b, int s) { return rtcGetLocalDescriptionType(pc, b, s); },
	                    "offer");
	CHECK_EQ(rtcGetLocalDescriptionType(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetRemoteDescriptionType) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetRemoteDescriptionType(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcGetRemoteDescriptionType(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcCreateOffer) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	int size = rtcCreateOffer(pc, nullptr, 0);
	CHECK_GT(size, 1);
	char tiny[4] = {'x', 'x', 'x', 'x'};
	CHECK_EQ(rtcCreateOffer(pc, tiny, 4), RTC_ERR_TOO_SMALL);
	CHECK_EQ(tiny[0], 'x');
	std::vector<char> buffer(size_t(size) + 256, 'x');
	int written = rtcCreateOffer(pc, buffer.data(), int(buffer.size()));
	CHECK_GT(written, 1);
	CHECK_EQ(std::strlen(buffer.data()) + 1, size_t(written));
	CHECK(contains(buffer.data(), "m=application"));
	CHECK_EQ(rtcCreateOffer(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcCreateAnswer) {
	int pc = createPeerConnection(true);
	CHECK_GT(rtcCreateAnswer(pc, nullptr, 0), 1); // generated even without a remote offer
	CHECK_EQ(rtcCreateAnswer(-1, nullptr, 0), RTC_ERR_INVALID);

	int offerer = createPeerConnection(true);
	int dc = rtcCreateDataChannel(offerer, "x");
	rtcSetLocalDescription(offerer, "offer");
	string offer =
	    readString([offerer](char *b, int s) { return rtcGetLocalDescription(offerer, b, s); });
	CHECK_EQ(rtcSetRemoteDescription(pc, offer.c_str(), "offer"), RTC_ERR_SUCCESS);
	char answer[8192];
	int written = rtcCreateAnswer(pc, answer, sizeof(answer));
	CHECK_GT(written, 1);
	CHECK(contains(answer, "m=application"));
	CHECK_EQ(rtcCreateAnswer(pc, answer, 1), RTC_ERR_TOO_SMALL);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(offerer);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetLocalAddress) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetLocalAddress(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcGetLocalAddress(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);

	Loopback &l = loopback();
	string address = readString([&](char *b, int s) { return rtcGetLocalAddress(l.a.pc, b, s); });
	CHECK_EQ(address.rfind("127.0.0.1:", 0), size_t(0));
	checkBufferContract([&](char *b, int s) { return rtcGetLocalAddress(l.a.pc, b, s); }, address);
}

TEST(capi, rtcGetRemoteAddress) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetRemoteAddress(pc, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcGetRemoteAddress(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);

	Loopback &l = loopback();
	string remoteOfA =
	    readString([&](char *b, int s) { return rtcGetRemoteAddress(l.a.pc, b, s); });
	string localOfB = readString([&](char *b, int s) { return rtcGetLocalAddress(l.b.pc, b, s); });
	CHECK_EQ(remoteOfA, localOfB);
	checkBufferContract([&](char *b, int s) { return rtcGetRemoteAddress(l.a.pc, b, s); },
	                    remoteOfA);
}

TEST(capi, rtcGetSelectedCandidatePair) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetSelectedCandidatePair(pc, nullptr, 0, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcGetSelectedCandidatePair(-1, nullptr, 0, nullptr, 0), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);

	Loopback &l = loopback();
	int max = rtcGetSelectedCandidatePair(l.a.pc, nullptr, 0, nullptr, 0);
	CHECK_GT(max, 1);
	std::vector<char> local(size_t(max), 'x'), remote(size_t(max), 'x');
	int ret = rtcGetSelectedCandidatePair(l.a.pc, local.data(), max, remote.data(), max);
	CHECK_EQ(ret, max);
	CHECK(contains(local.data(), "127.0.0.1"));
	CHECK(contains(remote.data(), "127.0.0.1"));
	CHECK(contains(local.data(), "typ host"));
	CHECK_EQ(std::max(std::strlen(local.data()), std::strlen(remote.data())) + 1, size_t(max));

	// Local fits but remote too small, and vice versa
	std::vector<char> tiny(2, 'x');
	CHECK_EQ(rtcGetSelectedCandidatePair(l.a.pc, local.data(), max, tiny.data(), 2),
	         RTC_ERR_TOO_SMALL);
	CHECK_EQ(rtcGetSelectedCandidatePair(l.a.pc, tiny.data(), 2, remote.data(), max),
	         RTC_ERR_TOO_SMALL);
	CHECK_EQ(rtcGetSelectedCandidatePair(l.a.pc, local.data(), -1, nullptr, 0), RTC_ERR_TOO_SMALL);
	// Only one of both requested
	CHECK_GT(rtcGetSelectedCandidatePair(l.a.pc, local.data(), max, nullptr, 0), 1);
}

TEST(capi, rtcIsNegotiationNeeded) {
	int pc = createPeerConnection(true);
	CHECK(!rtcIsNegotiationNeeded(pc));
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK(rtcIsNegotiationNeeded(pc));
	CHECK(!rtcIsNegotiationNeeded(-1));
	CHECK(!rtcIsNegotiationNeeded(dc)); // wrong kind
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetMaxDataChannelStream) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetMaxDataChannelStream(pc), 1023);
	CHECK_EQ(rtcGetMaxDataChannelStream(-1), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	CHECK_GT(rtcGetMaxDataChannelStream(l.a.pc), 0);
}

TEST(capi, rtcGetRemoteMaxMessageSize) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetRemoteMaxMessageSize(pc), 65536); // default when no remote description
	CHECK_EQ(rtcGetRemoteMaxMessageSize(-1), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	CHECK_EQ(rtcGetRemoteMaxMessageSize(l.a.pc), 262144);
}

// ---------------------------------------------------------------------------------------------
// Channel common API

namespace {

template <typename Setter, typename Callback>
void checkChannelCallbackSetter(Setter setter, Callback cb) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(setter(dc, cb), RTC_ERR_SUCCESS);
	CHECK_EQ(setter(dc, nullptr), RTC_ERR_SUCCESS);
#if RTC_ENABLE_MEDIA
	auto init = videoTrackInit("video", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(setter(tr, cb), RTC_ERR_SUCCESS);
	CHECK_EQ(setter(tr, nullptr), RTC_ERR_SUCCESS);
	rtcDeleteTrack(tr);
	CHECK_EQ(setter(tr, cb), RTC_ERR_INVALID);
#endif
	CHECK_EQ(setter(pc, cb), RTC_ERR_INVALID); // a peer connection is not a channel
	CHECK_EQ(setter(-1, cb), RTC_ERR_INVALID);
	rtcDeleteDataChannel(dc);
	CHECK_EQ(setter(dc, cb), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

// Creates a negotiated data channel pair with the given stream on the loopback connection
std::pair<int, int> negotiatedPair(uint16_t stream) {
	Loopback &l = loopback();
	rtcDataChannelInit init;
	std::memset(&init, 0, sizeof(init));
	init.negotiated = true;
	init.manualStream = true;
	init.stream = stream;
	int a = rtcCreateDataChannelEx(l.a.pc, "negotiated", &init);
	int b = rtcCreateDataChannelEx(l.b.pc, "negotiated", &init);
	if (a <= 0 || b <= 0 || !waitFor([&] { return rtcIsOpen(a) && rtcIsOpen(b); }))
		FAIL("negotiated data channel pair did not open");
	return {a, b};
}

} // namespace

TEST(capi, rtcSetOpenCallback) {
	checkChannelCallbackSetter(rtcSetOpenCallback, onOpen);
	Loopback &l = loopback();
	CHECK_GE(l.a.opened.load(), 1);
	CHECK_GE(l.b.opened.load(), 1);
}

TEST(capi, rtcSetClosedCallback) {
	checkChannelCallbackSetter(rtcSetClosedCallback, onClosed);
	Loopback &l = loopback();
	// Open a second in-band data channel and close it from side a
	const int before = l.b.closed;
	const int remoteBefore = l.b.dataChannel;
	int dc = rtcCreateDataChannel(l.a.pc, "closeme");
	CHECK(waitFor([&] { return l.b.dataChannel != remoteBefore && rtcIsOpen(dc); }));
	int remote = l.b.dataChannel;
	CHECK(waitFor([&] { return rtcIsOpen(remote); }));
	CHECK_EQ(rtcClose(dc), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.b.closed > before; }));
	CHECK(waitFor([&] { return rtcIsClosed(remote); }));
	CHECK_EQ(rtcDelete(dc), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDelete(remote), RTC_ERR_SUCCESS);
}

TEST(capi, rtcSetErrorCallback) { checkChannelCallbackSetter(rtcSetErrorCallback, onError); }

TEST(capi, rtcSetMessageCallback) {
	checkChannelCallbackSetter(rtcSetMessageCallback, onMessage);
	Loopback &l = loopback();
	int remote = l.dcB;
	CHECK_EQ(rtcSendMessage(l.dcA, "hello", -1), RTC_ERR_SUCCESS); // negative size: text
	const char binary[] = {'b', 'i', '\0', 'n'};
	CHECK_EQ(rtcSendMessage(l.dcA, binary, 4), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] {
		return l.b.hasMessage(remote, "t:hello") &&
		       l.b.hasMessage(remote, string("b:") + string(binary, 4));
	}));
	CHECK_EQ(rtcSendMessage(remote, "pong", -1), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.a.hasMessage(l.dcA, "t:pong"); }));
}

TEST(capi, rtcSendMessage) {
	Loopback &l = loopback();
	int remote = l.dcB;
	// Zero-length binary message with NULL data is allowed
	CHECK_EQ(rtcSendMessage(l.dcA, nullptr, 0), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.b.hasMessage(remote, "b:"); }));
	// Empty text message
	CHECK_EQ(rtcSendMessage(l.dcA, "", -1), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.b.hasMessage(remote, "t:"); }));
	// Text with an arbitrary negative size: the size is ignored, the string is read to its NUL
	CHECK_EQ(rtcSendMessage(l.dcA, "abc", -1000), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.b.hasMessage(remote, "t:abc"); }));
}

TEST(capi, rtcSendMessage_invalid) {
	CHECK_EQ(rtcSendMessage(-1, "x", 1), RTC_ERR_INVALID);
	Loopback &l = loopback();
	CHECK_EQ(rtcSendMessage(l.dcA, nullptr, 5), RTC_ERR_INVALID);
	CHECK_EQ(rtcSendMessage(l.dcA, nullptr, -1), RTC_ERR_INVALID);
	CHECK_EQ(rtcSendMessage(l.a.pc, "x", 1), RTC_ERR_INVALID); // wrong kind
	// Larger than the remote maximum message size
	std::vector<char> huge(size_t(rtcMaxMessageSize(l.dcA)) + 1, 'h');
	CHECK_EQ(rtcSendMessage(l.dcA, huge.data(), int(huge.size())), RTC_ERR_INVALID);
}

TEST(capi, rtcSendMessage_notOpen) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSendMessage(dc, "x", 1), RTC_ERR_FAILURE);
	rtcDeleteDataChannel(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcClose) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcClose(dc), RTC_ERR_SUCCESS);
	CHECK(rtcIsClosed(dc));
	CHECK_EQ(rtcClose(dc), RTC_ERR_SUCCESS); // idempotent
#if RTC_ENABLE_MEDIA
	auto init = videoTrackInit("video", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcClose(tr), RTC_ERR_SUCCESS);
	CHECK(rtcIsClosed(tr));
	rtcDeleteTrack(tr);
#endif
	CHECK_EQ(rtcClose(pc), RTC_ERR_INVALID);
	CHECK_EQ(rtcClose(-1), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcDelete) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcDelete(dc), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDelete(dc), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetDataChannelLabel(dc, nullptr, 0), RTC_ERR_INVALID);
#if RTC_ENABLE_MEDIA
	auto init = videoTrackInit("video", 1);
	int tr = rtcAddTrackEx(pc, &init);
	rtcPacketizerInit packetizer;
	std::memset(&packetizer, 0, sizeof(packetizer));
	packetizer.cname = "c";
	packetizer.clockRate = 90000;
	CHECK_EQ(rtcSetH264Packetizer(tr, &packetizer), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDelete(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetTrackMid(tr, nullptr, 0), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, nullptr), RTC_ERR_INVALID); // config erased too
#endif
	CHECK_EQ(rtcDelete(pc), RTC_ERR_INVALID); // peer connections use rtcDeletePeerConnection
	CHECK_EQ(rtcDeletePeerConnection(pc), RTC_ERR_SUCCESS);
}

TEST(capi, rtcIsOpen) {
	CHECK(!rtcIsOpen(-1));
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK(!rtcIsOpen(dc));
	CHECK(!rtcIsOpen(pc));
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	CHECK(rtcIsOpen(l.dcA));
}

TEST(capi, rtcIsClosed) {
	CHECK(!rtcIsClosed(-1));
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK(!rtcIsClosed(dc));
	rtcClose(dc);
	CHECK(rtcIsClosed(dc));
	rtcDelete(dc);
	CHECK(!rtcIsClosed(dc)); // deleted: unknown id
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcMaxMessageSize) {
	CHECK_EQ(rtcMaxMessageSize(-1), RTC_ERR_INVALID);
	Loopback &l = loopback();
	CHECK_EQ(rtcMaxMessageSize(l.dcA), 262144);
#if RTC_ENABLE_MEDIA
	CHECK_GT(rtcMaxMessageSize(l.trA), 0);
#endif
}

TEST(capi, rtcGetBufferedAmount) {
	CHECK_EQ(rtcGetBufferedAmount(-1), RTC_ERR_INVALID);
	Loopback &l = loopback();
	CHECK_GE(rtcGetBufferedAmount(l.dcA), 0);
}

TEST(capi, rtcSetBufferedAmountLowThreshold) {
	CHECK_EQ(rtcSetBufferedAmountLowThreshold(-1, 0), RTC_ERR_INVALID);
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSetBufferedAmountLowThreshold(dc, 1024), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetBufferedAmountLowThreshold(dc, 0), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetBufferedAmountLowThreshold(dc, -1), RTC_ERR_SUCCESS); // wraps to SIZE_MAX
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetBufferedAmountLowCallback) {
	checkChannelCallbackSetter(rtcSetBufferedAmountLowCallback, onBufferedAmountLow);
	auto [a, b] = negotiatedPair(100);
	Loopback &l = loopback();
	rtcSetMessageCallback(b, onMessage);
	CHECK_EQ(rtcSetBufferedAmountLowCallback(a, onBufferedAmountLow), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetBufferedAmountLowThreshold(a, 0), RTC_ERR_SUCCESS);
	std::vector<char> chunk(262144, 'z');
	const int before = l.a.bufferedAmountLow;
	for (int i = 0; i < 32; ++i)
		CHECK_EQ(rtcSendMessage(a, chunk.data(), int(chunk.size())), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.a.bufferedAmountLow > before; }));
	CHECK(waitFor([&] { return rtcGetBufferedAmount(a) == 0; }));
	rtcDelete(a);
	rtcDelete(b);
}

TEST(capi, rtcGetAvailableAmount) {
	CHECK_EQ(rtcGetAvailableAmount(-1), RTC_ERR_INVALID);
	auto [a, b] = negotiatedPair(102);
	CHECK_EQ(rtcGetAvailableAmount(b), 0);
	CHECK_EQ(rtcSendMessage(a, "12345", 5), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return rtcGetAvailableAmount(b) == 5; }));
	rtcDelete(a);
	rtcDelete(b);
}

TEST(capi, rtcSetAvailableCallback) {
	checkChannelCallbackSetter(rtcSetAvailableCallback, onAvailable);
	Loopback &l = loopback();
	auto [a, b] = negotiatedPair(104);
	CHECK_EQ(rtcSetAvailableCallback(b, onAvailable), RTC_ERR_SUCCESS);
	const int before = l.b.available;
	CHECK_EQ(rtcSendMessage(a, "x", 1), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return l.b.available > before; }));
	rtcDelete(a);
	rtcDelete(b);
}

TEST(capi, rtcReceiveMessage) {
	auto [a, b] = negotiatedPair(106);
	int size = 0;
	CHECK_EQ(rtcReceiveMessage(b, nullptr, &size), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcReceiveMessage(b, nullptr, nullptr), RTC_ERR_INVALID);
	CHECK_EQ(rtcReceiveMessage(-1, nullptr, &size), RTC_ERR_INVALID);

	// Binary message
	CHECK_EQ(rtcSendMessage(a, "binary", 6), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return rtcGetAvailableAmount(b) > 0; }));
	size = 0;
	CHECK_EQ(rtcReceiveMessage(b, nullptr, &size), RTC_ERR_SUCCESS); // peek size only
	CHECK_EQ(size, 6);
	char small[5];
	size = 5;
	CHECK_EQ(rtcReceiveMessage(b, small, &size), RTC_ERR_TOO_SMALL);
	CHECK_EQ(size, 6); // required size reported, message kept
	auto *exact = new char[6];
	size = 6;
	CHECK_EQ(rtcReceiveMessage(b, exact, &size), RTC_ERR_SUCCESS);
	CHECK_EQ(size, 6);
	CHECK_EQ(string(exact, 6), string("binary"));
	delete[] exact;
	CHECK_EQ(rtcReceiveMessage(b, nullptr, &size), RTC_ERR_NOT_AVAIL); // consumed

	// Text message: sizes are negative and include the terminating NUL
	CHECK_EQ(rtcSendMessage(a, "text", -1), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return rtcGetAvailableAmount(b) > 0; }));
	size = 0;
	CHECK_EQ(rtcReceiveMessage(b, nullptr, &size), RTC_ERR_SUCCESS);
	CHECK_EQ(size, -5);
	char four[4];
	size = 4; // one byte short for the NUL
	CHECK_EQ(rtcReceiveMessage(b, four, &size), RTC_ERR_TOO_SMALL);
	CHECK_EQ(size, -5);
	auto *text = new char[5];
	size = -5; // negative sizes are accepted (absolute value)
	CHECK_EQ(rtcReceiveMessage(b, text, &size), RTC_ERR_SUCCESS);
	CHECK_EQ(size, -5);
	CHECK_EQ(string(text), string("text"));
	delete[] text;
	CHECK_EQ(rtcReceiveMessage(b, nullptr, &size), RTC_ERR_NOT_AVAIL);

	rtcDelete(a);
	rtcDelete(b);
}

#if 0 // BUG: rtcReceiveMessage computes std::abs(*size) on INT_MIN (signed overflow, UB)
TEST(capi, rtcReceiveMessage_intMinSize) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	int size = INT_MIN;
	CHECK_EQ(rtcReceiveMessage(dc, nullptr, &size), RTC_ERR_NOT_AVAIL);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}
#endif

// ---------------------------------------------------------------------------------------------
// DataChannel

TEST(capi, rtcCreateDataChannel) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "label");
	CHECK_GT(dc, pc);
	CHECK_EQ(readString([dc](char *b, int s) { return rtcGetDataChannelLabel(dc, b, s); }),
	         string("label"));
	int unnamed = rtcCreateDataChannel(pc, nullptr);
	CHECK_GT(unnamed, dc);
	CHECK_EQ(
	    readString([unnamed](char *b, int s) { return rtcGetDataChannelLabel(unnamed, b, s); }),
	    string(""));
	CHECK_EQ(rtcCreateDataChannel(-1, "x"), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateDataChannel(dc, "x"), RTC_ERR_INVALID); // wrong kind
	rtcDelete(dc);
	rtcDelete(unnamed);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcCreateDataChannelEx) {
	int pc = createPeerConnection(true);
	rtcDataChannelInit init;
	std::memset(&init, 0, sizeof(init));
	init.reliability.unordered = true;
	init.reliability.unreliable = true;
	init.reliability.maxPacketLifeTime = 1500;
	init.protocol = "proto";
	init.negotiated = true;
	init.manualStream = true;
	init.stream = 42;
	int dc = rtcCreateDataChannelEx(pc, "ex", &init);
	CHECK_GT(dc, 0);
	CHECK_EQ(rtcGetDataChannelStream(dc), 42);
	CHECK_EQ(readString([dc](char *b, int s) { return rtcGetDataChannelProtocol(dc, b, s); }),
	         string("proto"));
	rtcReliability r;
	CHECK_EQ(rtcGetDataChannelReliability(dc, &r), RTC_ERR_SUCCESS);
	CHECK(r.unordered);
	CHECK(r.unreliable);
	CHECK_EQ(r.maxPacketLifeTime, 1500u);
	CHECK_EQ(r.maxRetransmits, 0u);

	// Retransmit-limited: maxPacketLifeTime 0 selects maxRetransmits
	init.reliability.unordered = false;
	init.reliability.maxPacketLifeTime = 0;
	init.reliability.maxRetransmits = 3;
	init.protocol = nullptr;
	init.stream = 44;
	int dc2 = rtcCreateDataChannelEx(pc, "ex2", &init);
	CHECK_EQ(rtcGetDataChannelReliability(dc2, &r), RTC_ERR_SUCCESS);
	CHECK(!r.unordered);
	CHECK(r.unreliable);
	CHECK_EQ(r.maxRetransmits, 3u);
	CHECK_EQ(r.maxPacketLifeTime, 0u);
	CHECK_EQ(readString([dc2](char *b, int s) { return rtcGetDataChannelProtocol(dc2, b, s); }),
	         string(""));

	// Reliable: limits are ignored
	init.reliability.unreliable = false;
	init.reliability.maxPacketLifeTime = 100;
	init.stream = 46;
	int dc3 = rtcCreateDataChannelEx(pc, "ex3", &init);
	CHECK_EQ(rtcGetDataChannelReliability(dc3, &r), RTC_ERR_SUCCESS);
	CHECK(!r.unreliable);
	CHECK_EQ(r.maxPacketLifeTime, 0u);

	int dc4 = rtcCreateDataChannelEx(pc, nullptr, nullptr);
	CHECK_GT(dc4, 0);
	CHECK_EQ(rtcCreateDataChannelEx(-1, "x", &init), RTC_ERR_INVALID);

	for (int id : {dc, dc2, dc3, dc4})
		rtcDelete(id);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG (src/impl/peerconnection.cpp emplaceDataChannel): a manual stream already in use is
      // accepted, the new channel is silently not registered (map emplace no-op) and never receives
TEST(capi, rtcCreateDataChannelEx_duplicateStream) {
	int pc = createPeerConnection(true);
	rtcDataChannelInit init;
	std::memset(&init, 0, sizeof(init));
	init.negotiated = true;
	init.manualStream = true;
	init.stream = 7;
	int dc = rtcCreateDataChannelEx(pc, "a", &init);
	CHECK_GT(dc, 0);
	CHECK_LT(rtcCreateDataChannelEx(pc, "b", &init), 0);
	rtcDeletePeerConnection(pc);
}
#endif

TEST(capi, rtcCreateDataChannelEx_streamTooHigh) {
	int pc = createPeerConnection(true);
	rtcDataChannelInit init;
	std::memset(&init, 0, sizeof(init));
	init.negotiated = true;
	init.manualStream = true;
	init.stream = 7;
	int dc = rtcCreateDataChannelEx(pc, "a", &init);
	CHECK_GT(dc, 0);
	init.stream = 65535; // above the maximum stream before negotiation (1023)
	CHECK_EQ(rtcCreateDataChannelEx(pc, "c", &init), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcDeleteDataChannel) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcDeleteDataChannel(dc), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeleteDataChannel(dc), RTC_ERR_INVALID);
	CHECK_EQ(rtcDeleteDataChannel(pc), RTC_ERR_INVALID);
#if RTC_ENABLE_MEDIA
	auto init = videoTrackInit("video", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcDeleteDataChannel(tr), RTC_ERR_INVALID); // a track is not a data channel
	rtcDeleteTrack(tr);
#endif
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetDataChannelStream) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcGetDataChannelStream(dc), RTC_ERR_NOT_AVAIL); // assigned on negotiation
	CHECK_EQ(rtcGetDataChannelStream(-1), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	int stream = rtcGetDataChannelStream(l.dcA);
	CHECK_GE(stream, 0);
	CHECK_EQ(rtcGetDataChannelStream(l.dcB), stream);
}

TEST(capi, rtcGetDataChannelLabel) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "a label with spaces");
	checkBufferContract([dc](char *b, int s) { return rtcGetDataChannelLabel(dc, b, s); },
	                    "a label with spaces");
	CHECK_EQ(rtcGetDataChannelLabel(-1, nullptr, 0), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetDataChannelLabel(pc, nullptr, 0), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetDataChannelLabel_empty) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "");
	checkBufferContract([dc](char *b, int s) { return rtcGetDataChannelLabel(dc, b, s); }, "");
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetDataChannelProtocol) {
	int pc = createPeerConnection(true);
	rtcDataChannelInit init;
	std::memset(&init, 0, sizeof(init));
	init.protocol = "chat-v2";
	int dc = rtcCreateDataChannelEx(pc, "x", &init);
	checkBufferContract([dc](char *b, int s) { return rtcGetDataChannelProtocol(dc, b, s); },
	                    "chat-v2");
	CHECK_EQ(rtcGetDataChannelProtocol(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetDataChannelReliability) {
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	rtcReliability r;
	std::memset(&r, 0xFF, sizeof(r));
	CHECK_EQ(rtcGetDataChannelReliability(dc, &r), RTC_ERR_SUCCESS);
	CHECK(!r.unordered);
	CHECK(!r.unreliable);
	CHECK_EQ(r.maxPacketLifeTime, 0u); // cleared
	CHECK_EQ(r.maxRetransmits, 0u);
	CHECK_EQ(rtcGetDataChannelReliability(dc, nullptr), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetDataChannelReliability(-1, &r), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

// ---------------------------------------------------------------------------------------------
// Track

#if RTC_ENABLE_MEDIA

TEST(capi, rtcAddTrack) {
	int pc = createPeerConnection(true);
	const char *media = "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
	                    "a=mid:custom\r\n"
	                    "a=sendonly\r\n"
	                    "a=rtpmap:96 VP8/90000\r\n";
	int tr = rtcAddTrack(pc, media);
	CHECK_GT(tr, 0);
	CHECK_EQ(readString([tr](char *b, int s) { return rtcGetTrackMid(tr, b, s); }),
	         string("custom"));
	rtcDirection direction = RTC_DIRECTION_UNKNOWN;
	CHECK_EQ(rtcGetTrackDirection(tr, &direction), RTC_ERR_SUCCESS);
	CHECK_EQ(direction, RTC_DIRECTION_SENDONLY);
	CHECK(rtcIsNegotiationNeeded(pc));
	CHECK_EQ(rtcAddTrack(pc, nullptr), RTC_ERR_INVALID);
	CHECK_EQ(rtcAddTrack(-1, media), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcAddTrack_malformed) {
	int pc = createPeerConnection(true);
	for (const char *sdp : {"", "garbage", "m=", "m=video", "m=video 9", "a=mid:x\r\n"}) {
		int tr = rtcAddTrack(pc, sdp);
		if (tr > 0)
			rtcDeleteTrack(tr);
		else
			CHECK(tr == RTC_ERR_INVALID || tr == RTC_ERR_FAILURE);
	}
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcAddTrackEx) {
	struct Expectation {
		rtcCodec codec;
		const char *format;
		const char *defaultMid;
		const char *kind;
	};
	const Expectation expectations[] = {
	    {RTC_CODEC_H264, "H264", "video", "m=video"},
	    {RTC_CODEC_VP8, "VP8", "video", "m=video"},
	    {RTC_CODEC_VP9, "VP9", "video", "m=video"},
	    {RTC_CODEC_H265, "H265", "video", "m=video"},
	    {RTC_CODEC_AV1, "AV1", "video", "m=video"},
	    {RTC_CODEC_OPUS, "opus", "audio", "m=audio"},
	    {RTC_CODEC_PCMU, "PCMU", "audio", "m=audio"},
	    {RTC_CODEC_PCMA, "PCMA", "audio", "m=audio"},
	    {RTC_CODEC_AAC, "MP4A-LATM", "audio", "m=audio"},
	};
	for (const auto &e : expectations) {
		int pc = createPeerConnection(true);
		rtcTrackInit init;
		std::memset(&init, 0, sizeof(init));
		init.direction = RTC_DIRECTION_SENDONLY;
		init.codec = e.codec;
		init.payloadType = 111;
		init.ssrc = 1234;
		int tr = rtcAddTrackEx(pc, &init);
		CHECK_GT(tr, 0);
		CHECK_EQ(readString([tr](char *b, int s) { return rtcGetTrackMid(tr, b, s); }),
		         string(e.defaultMid));
		string description =
		    readString([tr](char *b, int s) { return rtcGetTrackDescription(tr, b, s); });
		CHECK(contains(description, e.kind));
		CHECK(contains(description, string("a=rtpmap:111 ") + e.format));
		CHECK(contains(description, "a=ssrc:1234"));
		CHECK(contains(description, "a=sendonly"));
		int pt = 0;
		CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, e.format, &pt, 1), 1);
		CHECK_EQ(pt, 111);
		rtcDeleteTrack(tr);
		rtcDeletePeerConnection(pc);
	}
}

TEST(capi, rtcAddTrackEx_g722) {
	int pc = createPeerConnection(true);
	rtcTrackInit init;
	std::memset(&init, 0, sizeof(init));
	init.direction = RTC_DIRECTION_SENDRECV;
	init.codec = RTC_CODEC_G722;
	init.payloadType = 9;
	init.ssrc = 5;
	init.mid = "g722";
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_GT(tr, 0);
	string description =
	    readString([tr](char *b, int s) { return rtcGetTrackDescription(tr, b, s); });
	CHECK(contains(description, "m=audio"));
	CHECK(contains(description, "a=rtpmap:9 G722/8000"));
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG: rtcAddTrackEx defaults the mid of a G722 (audio) track to "video"
TEST(capi, rtcAddTrackEx_g722DefaultMid) {
	int pc = createPeerConnection(true);
	rtcTrackInit init;
	std::memset(&init, 0, sizeof(init));
	init.codec = RTC_CODEC_G722;
	init.payloadType = 9;
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(readString([tr](char *b, int s) { return rtcGetTrackMid(tr, b, s); }),
	         string("audio"));
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}
#endif

TEST(capi, rtcAddTrackEx_optionalFields) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 777);
	init.direction = RTC_DIRECTION_RECVONLY;
	init.profile = "profile-level-id=42e01f;packetization-mode=1";
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_GT(tr, 0);
	string description =
	    readString([tr](char *b, int s) { return rtcGetTrackDescription(tr, b, s); });
	CHECK(contains(description, "a=ssrc:777 cname:video-cname"));
	CHECK(contains(description, "a=ssrc:777 msid:stream1 track1"));
	CHECK(contains(description, "a=fmtp:96 profile-level-id=42e01f;packetization-mode=1"));
	CHECK(contains(description, "a=recvonly"));
	rtcDirection direction;
	CHECK_EQ(rtcGetTrackDirection(tr, &direction), RTC_ERR_SUCCESS);
	CHECK_EQ(direction, RTC_DIRECTION_RECVONLY);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcAddTrackEx_invalid) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcAddTrackEx(pc, nullptr), RTC_ERR_INVALID);
	auto init = videoTrackInit("v", 1);
	CHECK_EQ(rtcAddTrackEx(-1, &init), RTC_ERR_INVALID);
	init.codec = static_cast<rtcCodec>(77);
	CHECK_EQ(rtcAddTrackEx(pc, &init), RTC_ERR_INVALID);
	init.codec = static_cast<rtcCodec>(200); // within the enum's value range, not a codec
	init.mid = nullptr;
	CHECK_EQ(rtcAddTrackEx(pc, &init), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcAddTrackEx_duplicateMid) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("same", 1);
	int tr1 = rtcAddTrackEx(pc, &init);
	init.ssrc = 2;
	int tr2 = rtcAddTrackEx(pc, &init); // replaces the description of the existing mid
	CHECK_GT(tr1, 0);
	CHECK_GT(tr2, 0);
	rtcDeleteTrack(tr1);
	rtcDeleteTrack(tr2);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcDeleteTrack) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcDeleteTrack(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeleteTrack(tr), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetTrackDescription(tr, nullptr, 0), RTC_ERR_INVALID);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcDeleteTrack(dc), RTC_ERR_INVALID); // wrong kind
	CHECK_EQ(rtcDeleteTrack(pc), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetTrackDescription) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 9);
	int tr = rtcAddTrackEx(pc, &init);
	string description =
	    readString([tr](char *b, int s) { return rtcGetTrackDescription(tr, b, s); });
	CHECK_EQ(description.rfind("m=video", 0), size_t(0));
	checkBufferContract([tr](char *b, int s) { return rtcGetTrackDescription(tr, b, s); },
	                    description);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcGetTrackDescription(dc, nullptr, 0), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetTrackDescription(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetTrackMid) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("my-mid", 9);
	int tr = rtcAddTrackEx(pc, &init);
	checkBufferContract([tr](char *b, int s) { return rtcGetTrackMid(tr, b, s); }, "my-mid");
	CHECK_EQ(rtcGetTrackMid(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetTrackDirection) {
	int pc = createPeerConnection(true);
	const rtcDirection directions[] = {RTC_DIRECTION_SENDONLY, RTC_DIRECTION_RECVONLY,
	                                   RTC_DIRECTION_SENDRECV, RTC_DIRECTION_INACTIVE};
	int index = 0;
	for (auto d : directions) {
		string mid = "m" + std::to_string(index++);
		auto init = videoTrackInit(mid.c_str(), uint32_t(index));
		init.direction = d;
		int tr = rtcAddTrackEx(pc, &init);
		rtcDirection direction = RTC_DIRECTION_UNKNOWN;
		CHECK_EQ(rtcGetTrackDirection(tr, &direction), RTC_ERR_SUCCESS);
		CHECK_EQ(direction, d);
		CHECK_EQ(rtcGetTrackDirection(tr, nullptr), RTC_ERR_INVALID);
		rtcDeleteTrack(tr);
	}
	rtcDirection direction;
	CHECK_EQ(rtcGetTrackDirection(-1, &direction), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcRequestKeyframe) {
	CHECK_EQ(rtcRequestKeyframe(-1), RTC_ERR_INVALID);
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcRequestKeyframe(tr), RTC_ERR_SUCCESS); // not open: no-op
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	CHECK_EQ(rtcRequestKeyframe(l.b.lastTrack), RTC_ERR_SUCCESS);
}

TEST(capi, rtcRequestBitrate) {
	CHECK_EQ(rtcRequestBitrate(-1, 1000), RTC_ERR_INVALID);
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcRequestBitrate(tr, 0), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcRequestBitrate(tr, UINT_MAX), RTC_ERR_SUCCESS);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
	Loopback &l = loopback();
	CHECK_EQ(rtcRequestBitrate(l.b.lastTrack, 500000), RTC_ERR_SUCCESS);
}

TEST(capi, rtcSendMessage_rtpOverTrack) {
	Loopback &l = loopback();
	// The track announced first on side b with mid "video" receives raw RTP
	int remote = l.b.track("video");
	CHECK_GT(remote, 0);
	CHECK(remote != l.trA);
	string packet = rtpPacket(96, 1, 1000, 42, "payload");
	CHECK_EQ(rtcSendMessage(l.trA, packet.data(), int(packet.size())), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] {
		for (const auto &[id, message] : l.b.received())
			if (id == remote && message.size() >= 2 + 12 && message.substr(2 + 12) == "payload")
				return true;
		return false;
	}));
}

TEST(capi, rtcSetFrameCallback) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 1);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcSetFrameCallback(tr, onFrame), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetFrameCallback(tr, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetFrameCallback(-1, onFrame), RTC_ERR_INVALID);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSetFrameCallback(dc, onFrame), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);

	// Live: H264 depacketizer on the receiving "frames" track
	Loopback &l = loopback();
	int remote = l.b.track("frames");
	CHECK_GT(remote, 0);
	CHECK_EQ(rtcSetH264Depacketizer(remote, RTC_NAL_SEPARATOR_LONG_START_SEQUENCE),
	         RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetFrameCallback(remote, onFrame), RTC_ERR_SUCCESS);
	const string nal("\x65\x88\x84\x00", 4); // single IDR NAL unit
	for (uint16_t seq = 10; seq < 14; ++seq) {
		string packet = rtpPacket(97, seq, 9000u * seq, 43, nal, true);
		CHECK_EQ(rtcSendMessage(l.trFrameA, packet.data(), int(packet.size())), RTC_ERR_SUCCESS);
	}
	CHECK(waitFor([&] { return l.b.frames > 0; }));
	CHECK_EQ(l.b.frameTimestamp.load() % 9000u, 0u);
}

TEST(capi, setSSRC) {
	Description::Video video("v");
	setSSRC(&video, 1111, "cname", "msid", "track");
	setSSRC(&video, 2222, nullptr, nullptr, nullptr);
	auto ssrcs = video.getSSRCs();
	CHECK_EQ(ssrcs.size(), size_t(2));
	CHECK_EQ(video.getCNameForSsrc(1111), std::make_optional(string("cname")));
	CHECK(!video.getCNameForSsrc(2222).has_value());
	CHECK(contains(string(video), "a=ssrc:1111 msid:msid track"));
}

TEST(capi, rtcCreateOpaqueMessage) {
	char data[] = {1, 2, 3, 4};
	rtcMessage *msg = rtcCreateOpaqueMessage(data, 4);
	CHECK(msg != nullptr);
	auto *message = reinterpret_cast<Message *>(msg);
	CHECK_EQ(message->size(), size_t(4));
	CHECK_EQ(std::to_integer<int>((*message)[3]), 4);
	rtcDeleteOpaqueMessage(msg);

	rtcMessage *empty = rtcCreateOpaqueMessage(nullptr, 0);
	CHECK(empty != nullptr);
	CHECK_EQ(reinterpret_cast<Message *>(empty)->size(), size_t(0));
	rtcDeleteOpaqueMessage(empty);
}

#if 0 // BUG: rtcCreateOpaqueMessage has no wrap(): a negative size throws std::length_error through
      // extern "C" (terminate)
TEST(capi, rtcCreateOpaqueMessage_negativeSize) {
	char data[4] = {};
	CHECK(rtcCreateOpaqueMessage(data, -1) == nullptr);
}
#endif

TEST(capi, rtcDeleteOpaqueMessage) {
	rtcDeleteOpaqueMessage(nullptr); // no-op
	char data[] = "abc";
	rtcDeleteOpaqueMessage(rtcCreateOpaqueMessage(data, 3));
}

namespace {

std::atomic<int> interceptCount{0};

void *onInterceptCycle(int, const char *message, int size, void *) {
	switch (interceptCount++ % 3) {
	case 0:
		return nullptr; // drop
	case 1:
		return const_cast<char *>(message); // forward
	default:
		return rtcCreateOpaqueMessage(const_cast<char *>(message), size); // replace
	}
}

} // namespace

TEST(capi, rtcSetMediaInterceptorCallback_invoked) {
	// Single track only: with more tracks the interceptor bug below crashes. Only the invocation
	// is checked, the forwarding result is wrong (see the BUG reproducer).
	static Side a, b;
	a.pc = createPeerConnection();
	b.pc = createPeerConnection();
	a.remote = &b;
	b.remote = &a;
	installCallbacks(a);
	installCallbacks(b);
	CHECK_EQ(rtcSetMediaInterceptorCallback(b.pc, onInterceptCycle), RTC_ERR_SUCCESS);
	auto video = videoTrackInit("v", 601);
	int tr = rtcAddTrackEx(a.pc, &video);
	int dc = rtcCreateDataChannel(a.pc, "trigger");
	CHECK(waitFor([&] { return rtcIsOpen(tr) && rtcIsOpen(dc); }));
	for (uint16_t seq = 0; seq < 6; ++seq) {
		string packet = rtpPacket(96, seq, seq, 601, "x");
		CHECK_EQ(rtcSendMessage(tr, packet.data(), int(packet.size())), RTC_ERR_SUCCESS);
	}
	CHECK(waitFor([&] { return interceptCount >= 6; }));
	rtcDelete(dc);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(a.pc);
	rtcDeletePeerConnection(b.pc);
}

TEST(capi, rtcSetMediaInterceptorCallback) {
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcSetMediaInterceptorCallback(pc, onIntercept), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetMediaInterceptorCallback(pc, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetMediaInterceptorCallback(-1, onIntercept), RTC_ERR_INVALID);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcSetMediaInterceptorCallback(dc, onIntercept), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG: MediaInterceptor::incoming never swaps `result` back into `messages`: forwarded
      // messages are nulled (dropped, and with >1 track dispatchMedia dereferences nullptr),
      // dropped ones are delivered
TEST(capi, rtcSetMediaInterceptorCallback_forwards) {
	static Side a, b;
	a.pc = createPeerConnection();
	b.pc = createPeerConnection();
	a.remote = &b;
	b.remote = &a;
	installCallbacks(a);
	installCallbacks(b);
	CHECK_EQ(rtcSetMediaInterceptorCallback(b.pc, onIntercept), RTC_ERR_SUCCESS);
	auto v1 = videoTrackInit("v1", 501);
	auto v2 = videoTrackInit("v2", 502);
	int tr1 = rtcAddTrackEx(a.pc, &v1);
	int tr2 = rtcAddTrackEx(a.pc, &v2);
	int dc = rtcCreateDataChannel(a.pc, "trigger");
	CHECK(waitFor([&] { return rtcIsOpen(tr1) && rtcIsOpen(tr2) && b.lastTrack != 0; }));
	string packet = rtpPacket(96, 1, 1, 501, "intercepted");
	CHECK_EQ(rtcSendMessage(tr1, packet.data(), int(packet.size())), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return b.intercepted > 0; }));
	CHECK(waitFor([&] {
		for (const auto &[id, message] : b.received())
			if (message.size() > 14 && message.substr(14) == "intercepted")
				return true;
		return false;
	}));
	rtcDeletePeerConnection(a.pc);
	rtcDeletePeerConnection(b.pc);
}
#endif

// ---------------------------------------------------------------------------------------------
// Packetizers

namespace {

rtcPacketizerInit packetizerInit(uint32_t clockRate) {
	rtcPacketizerInit init;
	std::memset(&init, 0, sizeof(init));
	init.ssrc = 42;
	init.cname = "cname";
	init.payloadType = 96;
	init.clockRate = clockRate;
	init.sequenceNumber = 100;
	init.timestamp = 5000;
	return init;
}

void checkPacketizer(int (*setter)(int, const rtcPacketizerInit *), uint32_t clockRate) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	auto init = packetizerInit(clockRate);
	CHECK_EQ(setter(tr, &init), RTC_ERR_SUCCESS);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 5000u);
	CHECK_EQ(rtcTransformSecondsToTimestamp(tr, 1.0, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, clockRate);

	CHECK_EQ(setter(tr, nullptr), RTC_ERR_INVALID);
	init.cname = nullptr;
	CHECK_EQ(setter(tr, &init), RTC_ERR_INVALID);
	init.cname = "cname";
	CHECK_EQ(setter(-1, &init), RTC_ERR_INVALID);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(setter(dc, &init), RTC_ERR_INVALID);
	rtcDelete(dc);
	rtcDeleteTrack(tr);
	CHECK_EQ(setter(tr, &init), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

void checkDepacketizer(const std::function<int(int)> &setter) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	CHECK_EQ(setter(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(setter(tr), RTC_ERR_SUCCESS); // replace
	CHECK_EQ(setter(-1), RTC_ERR_INVALID);
	CHECK_EQ(setter(pc), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	CHECK_EQ(setter(tr), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

} // namespace

TEST(capi, rtcSetH264Packetizer) {
	checkPacketizer(rtcSetH264Packetizer, 90000);
	// All NAL separators and an explicit fragment size are accepted
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	auto init = packetizerInit(90000);
	init.maxFragmentSize = 100;
	for (auto separator :
	     {RTC_NAL_SEPARATOR_LENGTH, RTC_NAL_SEPARATOR_LONG_START_SEQUENCE,
	      RTC_NAL_SEPARATOR_SHORT_START_SEQUENCE, RTC_NAL_SEPARATOR_START_SEQUENCE}) {
		init.nalSeparator = separator;
		CHECK_EQ(rtcSetH264Packetizer(tr, &init), RTC_ERR_SUCCESS);
	}
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG: setting a second packetizer keeps the first RTP config in rtpConfigMap (emplace does
      // not overwrite), timestamp APIs use the stale config
TEST(capi, rtcSetH264Packetizer_replaceConfig) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	auto first = packetizerInit(90000);
	CHECK_EQ(rtcSetH264Packetizer(tr, &first), RTC_ERR_SUCCESS);
	auto second = packetizerInit(48000);
	second.timestamp = 7;
	CHECK_EQ(rtcSetOpusPacketizer(tr, &second), RTC_ERR_SUCCESS);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcTransformSecondsToTimestamp(tr, 1.0, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 48000u); // got 90000
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 7u); // got 5000
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}
#endif

TEST(capi, rtcSetH265Packetizer) { checkPacketizer(rtcSetH265Packetizer, 90000); }

TEST(capi, rtcSetAV1Packetizer) {
	checkPacketizer(rtcSetAV1Packetizer, 90000);
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	auto init = packetizerInit(90000);
	init.obuPacketization = RTC_OBU_PACKETIZED_TEMPORAL_UNIT;
	init.maxFragmentSize = 500;
	CHECK_EQ(rtcSetAV1Packetizer(tr, &init), RTC_ERR_SUCCESS);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetVP8Packetizer) { checkPacketizer(rtcSetVP8Packetizer, 90000); }
TEST(capi, rtcSetVP9Packetizer) { checkPacketizer(rtcSetVP9Packetizer, 90000); }
TEST(capi, rtcSetOpusPacketizer) { checkPacketizer(rtcSetOpusPacketizer, 48000); }
TEST(capi, rtcSetAACPacketizer) { checkPacketizer(rtcSetAACPacketizer, 44100); }
TEST(capi, rtcSetPCMUPacketizer) { checkPacketizer(rtcSetPCMUPacketizer, 8000); }
TEST(capi, rtcSetPCMAPacketizer) { checkPacketizer(rtcSetPCMAPacketizer, 8000); }
TEST(capi, rtcSetG722Packetizer) { checkPacketizer(rtcSetG722Packetizer, 8000); }

TEST(capi, rtcSetAV1Depacketizer) {
	checkDepacketizer([](int tr) { return rtcSetAV1Depacketizer(tr, RTC_OBU_PACKETIZED_OBU); });
	checkDepacketizer(
	    [](int tr) { return rtcSetAV1Depacketizer(tr, RTC_OBU_PACKETIZED_TEMPORAL_UNIT); });
}

TEST(capi, rtcSetH264Depacketizer) {
	checkDepacketizer(
	    [](int tr) { return rtcSetH264Depacketizer(tr, RTC_NAL_SEPARATOR_START_SEQUENCE); });
	checkDepacketizer(
	    [](int tr) { return rtcSetH264Depacketizer(tr, RTC_NAL_SEPARATOR_SHORT_START_SEQUENCE); });
}

TEST(capi, rtcSetH264Depacketizer_lengthSeparatorUnsupported) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	CHECK_EQ(rtcSetH264Depacketizer(tr, RTC_NAL_SEPARATOR_LENGTH), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetH265Depacketizer) {
	checkDepacketizer(
	    [](int tr) { return rtcSetH265Depacketizer(tr, RTC_NAL_SEPARATOR_SHORT_START_SEQUENCE); });
}

TEST(capi, rtcSetVP8Depacketizer) { checkDepacketizer(rtcSetVP8Depacketizer); }
TEST(capi, rtcSetVP9Depacketizer) { checkDepacketizer(rtcSetVP9Depacketizer); }
TEST(capi, rtcSetOpusDepacketizer) { checkDepacketizer(rtcSetOpusDepacketizer); }
TEST(capi, rtcSetAACDepacketizer) { checkDepacketizer(rtcSetAACDepacketizer); }
TEST(capi, rtcSetPCMUDepacketizer) { checkDepacketizer(rtcSetPCMUDepacketizer); }
TEST(capi, rtcSetPCMADepacketizer) { checkDepacketizer(rtcSetPCMADepacketizer); }
TEST(capi, rtcSetG722Depacketizer) { checkDepacketizer(rtcSetG722Depacketizer); }

// ---------------------------------------------------------------------------------------------
// Media handler chain

namespace {

std::atomic<int> pliCount{0};
std::atomic<unsigned int> rembBitrate{0};

void onPli(int, void *) { pliCount++; }
void onRemb(int, unsigned int bitrate, void *) { rembBitrate = bitrate; }

int trackWithPacketizer(int pc) {
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	auto init = packetizerInit(90000);
	if (rtcSetH264Packetizer(tr, &init) != RTC_ERR_SUCCESS)
		FAIL("packetizer");
	return tr;
}

} // namespace

TEST(capi, rtcChainRtcpReceivingSession) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	uint64_t rtp = 1, ntp = 1;
	CHECK_EQ(rtcGetTrackRtcpSyncTimestamps(tr, &rtp, &ntp), RTC_ERR_INVALID); // no session yet
	CHECK_EQ(rtcChainRtcpReceivingSession(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRtcpReceivingSession(-1), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetTrackRtcpSyncTimestamps(tr, &rtp, &ntp), RTC_ERR_SUCCESS);
	CHECK_EQ(rtp, uint64_t(0));
	CHECK_EQ(ntp, uint64_t(0));
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcChainRtcpSrReporter) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	CHECK_EQ(rtcChainRtcpSrReporter(tr), RTC_ERR_INVALID); // requires a packetizer config
	auto init = packetizerInit(90000);
	CHECK_EQ(rtcSetH264Packetizer(tr, &init), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRtcpSrReporter(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRtcpSrReporter(-1), RTC_ERR_INVALID);
	uint32_t timestamp = 1;
	CHECK_EQ(rtcGetLastTrackSenderReportTimestamp(tr, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 0u);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcChainRtcpNackResponder) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcChainRtcpNackResponder(tr, RTC_DEFAULT_MAX_STORED_PACKET_COUNT), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRtcpNackResponder(-1, 1), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

#if 0 // BUG: rtcChainRtcpNackResponder(tr, 0) passes 0 to RtcpNackResponder::Storage,
      // assert(maxSize > 0) aborts (Debug); no validation in the C API
TEST(capi, rtcChainRtcpNackResponder_zero) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcChainRtcpNackResponder(tr, 0), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}
#endif

TEST(capi, rtcChainPliHandler) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcChainPliHandler(tr, onPli), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainPliHandler(-1, onPli), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcChainRembHandler) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcChainRembHandler(tr, onRemb), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRembHandler(-1, onRemb), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcChainPliHandler_live) {
	// Side b requests a keyframe and a bitrate (RTCP PLI and REMB) from side a's "video" track
	Loopback &l = loopback();
	int remote = l.b.track("video");
	CHECK_GT(remote, 0);
	CHECK_EQ(rtcChainPliHandler(l.trA, onPli), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRembHandler(l.trA, onRemb), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainRtcpReceivingSession(remote), RTC_ERR_SUCCESS);
	// The receiving session learns the sender SSRC from incoming RTP
	string packet = rtpPacket(96, 100, 100, 42, "learn");
	CHECK_EQ(rtcSendMessage(l.trA, packet.data(), int(packet.size())), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] {
		rtcRequestKeyframe(remote);
		return pliCount > 0;
	}));
	CHECK(waitFor([&] {
		rtcRequestBitrate(remote, 300000);
		return rembBitrate > 0;
	}));
	CHECK_GT(rembBitrate.load(), 200000u);
}

TEST(capi, rtcChainPacingHandler) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcChainPacingHandler(tr, 1e6, 5), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcChainPacingHandler(-1, 1e6, 5), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcTransformSecondsToTimestamp) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcTransformSecondsToTimestamp(tr, 2.5, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 225000u);
	CHECK_EQ(rtcTransformSecondsToTimestamp(tr, 0.0, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 0u);
	CHECK_EQ(rtcTransformSecondsToTimestamp(tr, 1.0, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcTransformSecondsToTimestamp(-1, 1.0, &timestamp), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcTransformTimestampToSeconds) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	double seconds = 0;
	CHECK_EQ(rtcTransformTimestampToSeconds(tr, 45000, &seconds), RTC_ERR_SUCCESS);
	CHECK_EQ(seconds, 0.5);
	CHECK_EQ(rtcTransformTimestampToSeconds(tr, 45000, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcTransformTimestampToSeconds(-1, 1, &seconds), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetCurrentTrackTimestamp) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 5000u);
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetCurrentTrackTimestamp(-1, &timestamp), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcSetTrackRtpTimestamp) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	CHECK_EQ(rtcSetTrackRtpTimestamp(tr, 0xFFFFFFFF), RTC_ERR_SUCCESS);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcGetCurrentTrackTimestamp(tr, &timestamp), RTC_ERR_SUCCESS);
	CHECK_EQ(timestamp, 0xFFFFFFFFu);
	CHECK_EQ(rtcSetTrackRtpTimestamp(-1, 1), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetLastTrackSenderReportTimestamp) {
	int pc = createPeerConnection(true);
	int tr = trackWithPacketizer(pc);
	uint32_t timestamp = 0;
	CHECK_EQ(rtcGetLastTrackSenderReportTimestamp(tr, &timestamp), RTC_ERR_INVALID); // no reporter
	CHECK_EQ(rtcChainRtcpSrReporter(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetLastTrackSenderReportTimestamp(tr, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetLastTrackSenderReportTimestamp(-1, &timestamp), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetTrackRtcpSyncTimestamps) {
	int pc = createPeerConnection(true);
	auto trackInit = videoTrackInit("v", 42);
	int tr = rtcAddTrackEx(pc, &trackInit);
	CHECK_EQ(rtcChainRtcpReceivingSession(tr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetTrackRtcpSyncTimestamps(tr, nullptr, nullptr), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcGetTrackRtcpSyncTimestamps(-1, nullptr, nullptr), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	CHECK_EQ(rtcGetTrackRtcpSyncTimestamps(tr, nullptr, nullptr), RTC_ERR_INVALID);
	rtcDeletePeerConnection(pc);
}

// ---------------------------------------------------------------------------------------------
// SDP helpers

namespace {

const char *const kSdp = "v=0\r\n"
                         "o=- 1 1 IN IP4 127.0.0.1\r\n"
                         "s=-\r\n"
                         "t=0 0\r\n"
                         "m=audio 9 UDP/TLS/RTP/SAVPF 111 0 112\r\n"
                         "a=mid:0\r\n"
                         "a=sendrecv\r\n"
                         "a=rtpmap:111 opus/48000/2\r\n"
                         "a=rtpmap:0 PCMU/8000\r\n"
                         "a=rtpmap:112 OPUS/48000/2\r\n"
                         "a=ssrc:1001 cname:audio\r\n"
                         "a=ssrc:1002 cname:audio\r\n"
                         "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
                         "a=mid:1\r\n"
                         "a=sendrecv\r\n"
                         "a=rtpmap:96 H264/90000\r\n"
                         "a=rtpmap:97 VP8/90000\r\n"
                         "a=ssrc:2001 cname:video\r\n";

std::vector<int> sorted(std::vector<int> v) {
	std::sort(v.begin(), v.end());
	return v;
}

} // namespace

TEST(capi, rtcGetTrackPayloadTypesForCodec) {
	int pc = createPeerConnection(true);
	const char *media = "m=audio 9 UDP/TLS/RTP/SAVPF 111 112 0\r\n"
	                    "a=mid:a\r\n"
	                    "a=sendrecv\r\n"
	                    "a=rtpmap:111 opus/48000/2\r\n"
	                    "a=rtpmap:112 opus/48000/2\r\n"
	                    "a=rtpmap:0 PCMU/8000\r\n";
	int tr = rtcAddTrack(pc, media);
	CHECK_GT(tr, 0);
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "opus", nullptr, 0), 2);
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "OPUS", nullptr, 0), 2); // case-insensitive
	int one[1] = {-7};
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "opus", one, 1), RTC_ERR_TOO_SMALL);
	CHECK_EQ(one[0], -7); // untouched
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "opus", one, -1), RTC_ERR_TOO_SMALL);
	auto *exact = new int[2];
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "opus", exact, 2), 2);
	CHECK_EQ(sorted({exact[0], exact[1]}), (std::vector<int>{111, 112}));
	delete[] exact;
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "vp8", one, 1), 0);
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, "vp8", one, 0), 0);
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(tr, nullptr, nullptr, 0), RTC_ERR_FAILURE);
	CHECK_EQ(rtcGetTrackPayloadTypesForCodec(-1, "opus", nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetSsrcsForTrack) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 0xDEADBEEF);
	int tr = rtcAddTrackEx(pc, &init);
	CHECK_EQ(rtcGetSsrcsForTrack(tr, nullptr, 0), 1);
	uint32_t ssrc = 0;
	CHECK_EQ(rtcGetSsrcsForTrack(tr, &ssrc, 0), RTC_ERR_TOO_SMALL);
	CHECK_EQ(rtcGetSsrcsForTrack(tr, &ssrc, -5), RTC_ERR_TOO_SMALL);
	CHECK_EQ(ssrc, 0u);
	auto *exact = new uint32_t[1];
	CHECK_EQ(rtcGetSsrcsForTrack(tr, exact, 1), 1);
	CHECK_EQ(exact[0], 0xDEADBEEFu);
	delete[] exact;
	CHECK_EQ(rtcGetSsrcsForTrack(-1, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);

	int empty = rtcAddTrack(pc, "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:e\r\n"
	                            "a=rtpmap:96 VP8/90000\r\n");
	CHECK_EQ(rtcGetSsrcsForTrack(empty, nullptr, 0), 0);
	CHECK_EQ(rtcGetSsrcsForTrack(empty, &ssrc, 0), 0);
	rtcDeleteTrack(empty);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetCNameForSsrc) {
	int pc = createPeerConnection(true);
	auto init = videoTrackInit("v", 31337);
	int tr = rtcAddTrackEx(pc, &init);
	checkBufferContract([tr](char *b, int s) { return rtcGetCNameForSsrc(tr, 31337, b, s); },
	                    "video-cname");
	CHECK_EQ(rtcGetCNameForSsrc(tr, 1, nullptr, 0), 0); // unknown SSRC: 0, not an error code
	CHECK_EQ(rtcGetCNameForSsrc(-1, 31337, nullptr, 0), RTC_ERR_INVALID);
	rtcDeleteTrack(tr);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetSsrcsForType) {
	CHECK_EQ(rtcGetSsrcsForType("audio", kSdp, nullptr, 0), 2);
	CHECK_EQ(rtcGetSsrcsForType("AUDIO", kSdp, nullptr, 0), 2);
	uint32_t one[1] = {0};
	CHECK_EQ(rtcGetSsrcsForType("audio", kSdp, one, 1), RTC_ERR_TOO_SMALL);
	auto *exact = new uint32_t[2];
	CHECK_EQ(rtcGetSsrcsForType("audio", kSdp, exact, 2), 2);
	std::vector<uint32_t> ssrcs(exact, exact + 2);
	std::sort(ssrcs.begin(), ssrcs.end());
	CHECK_EQ(ssrcs, (std::vector<uint32_t>{1001, 1002}));
	delete[] exact;
	CHECK_EQ(rtcGetSsrcsForType("video", kSdp, one, 1), 1);
	CHECK_EQ(one[0], 2001u);
	CHECK_EQ(rtcGetSsrcsForType("application", kSdp, one, 1), 0);
	CHECK_EQ(rtcGetSsrcsForType(nullptr, kSdp, one, 1), RTC_ERR_FAILURE);
	CHECK_EQ(rtcGetSsrcsForType("audio", nullptr, one, 1), RTC_ERR_FAILURE);
	CHECK_EQ(rtcGetSsrcsForType("audio", "", one, 1), 0);
}

TEST(capi, rtcSetSsrcForType) {
	rtcSsrcForTypeInit init = {4242, "newcname", "newmsid", "newtrack"};
	int size = rtcSetSsrcForType("audio", kSdp, nullptr, 0, &init);
	CHECK_GT(size, 1);
	std::vector<char> small(size_t(size), 'x');
	CHECK_EQ(rtcSetSsrcForType("audio", kSdp, small.data(), size - 1, &init), RTC_ERR_TOO_SMALL);
	auto *exact = new char[size_t(size)];
	CHECK_EQ(rtcSetSsrcForType("audio", kSdp, exact, size, &init), size);
	string sdp(exact);
	delete[] exact;
	CHECK_EQ(int(sdp.size()) + 1, size);
	CHECK(contains(sdp, "a=ssrc:4242 cname:newcname"));
	CHECK(contains(sdp, "a=ssrc:4242 msid:newmsid newtrack"));
	CHECK_EQ(rtcGetSsrcsForType("audio", sdp.c_str(), nullptr, 0), 3);
	CHECK_EQ(rtcGetSsrcsForType("video", sdp.c_str(), nullptr, 0), 1);

	// Unmatched type: SDP is re-serialized unchanged in content
	rtcSsrcForTypeInit bare = {1, nullptr, nullptr, nullptr};
	char buffer[4096];
	CHECK_GT(rtcSetSsrcForType("application", kSdp, buffer, sizeof(buffer), &bare), 1);
	CHECK(!contains(buffer, "a=ssrc:1 "));
	CHECK_EQ(rtcSetSsrcForType(nullptr, kSdp, buffer, sizeof(buffer), &init), RTC_ERR_FAILURE);
}

#if 0 // BUG: rtcSetSsrcForType dereferences a NULL init when the media type matches (segfault)
TEST(capi, rtcSetSsrcForType_nullInit) {
	char buffer[4096];
	CHECK_EQ(rtcSetSsrcForType("audio", kSdp, buffer, sizeof(buffer), nullptr), RTC_ERR_INVALID);
}
#endif

TEST(capi, rtcGetPayloadTypesForCodec) {
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "opus", nullptr, 0), 2);
	int one[1] = {-1};
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "opus", one, 1), RTC_ERR_TOO_SMALL);
	CHECK_EQ(one[0], -1);
	auto *exact = new int[2];
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "OpUs", exact, 2), 2);
	CHECK_EQ(sorted({exact[0], exact[1]}), (std::vector<int>{111, 112}));
	delete[] exact;
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "h264", one, 1), 1);
	CHECK_EQ(one[0], 96);
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "av1", one, 1), 0);
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, "opus", one, INT_MIN), RTC_ERR_TOO_SMALL);
	CHECK_EQ(rtcGetPayloadTypesForCodec(nullptr, "opus", one, 1), RTC_ERR_FAILURE);
	CHECK_EQ(rtcGetPayloadTypesForCodec(kSdp, nullptr, one, 1), RTC_ERR_FAILURE);
	CHECK_EQ(rtcGetPayloadTypesForCodec("garbage", "opus", one, 1), 0);
}

TEST(capi, rtcGetPayloadTypesForCodec_adversarial) {
	// Malformed rtpmap lines, missing rtpmap for listed payload types, huge payload types
	const char *sdp = "v=0\r\n"
	                  "m=audio 9 UDP/TLS/RTP/SAVPF 111 999999999999 -5 abc\r\n"
	                  "a=mid:0\r\n"
	                  "a=rtpmap:111\r\n"
	                  "a=rtpmap:\r\n"
	                  "a=rtpmap:abc opus/48000\r\n"
	                  "a=rtpmap:4294967297 opus/48000\r\n"
	                  "a=fmtp:111\r\n"
	                  "m=video\r\n"
	                  "m=\r\n";
	int ret = rtcGetPayloadTypesForCodec(sdp, "opus", nullptr, 0);
	CHECK(ret >= 0 || ret == RTC_ERR_INVALID || ret == RTC_ERR_FAILURE);
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
TEST(capi, rtcSetNeedsToSendRtcpSr) {
	CHECK_EQ(rtcSetNeedsToSendRtcpSr(-1), RTC_ERR_SUCCESS); // deprecated no-op
	CHECK_EQ(rtcSetNeedsToSendRtcpSr(0), RTC_ERR_SUCCESS);
}
#pragma GCC diagnostic pop

#endif // RTC_ENABLE_MEDIA

// ---------------------------------------------------------------------------------------------
// WebSocket

#if RTC_ENABLE_WEBSOCKET

namespace {

struct WsContext {
	std::atomic<int> server{0};
	std::atomic<int> client{0}; // server-side WebSocket of the accepted client
	std::atomic<void *> clientUserPointer{nullptr};
	std::atomic<int> clients{0};
};

WsContext wsContext;
Side wsSide;

void onWsClient(int wsserver, int ws, void *ptr) {
	auto *context = static_cast<WsContext *>(ptr);
	context->server = wsserver;
	context->clientUserPointer = rtcGetUserPointer(ws);
	rtcSetUserPointer(ws, &wsSide);
	rtcSetMessageCallback(ws, onMessage);
	rtcSetOpenCallback(ws, onOpen);
	rtcSetClosedCallback(ws, onClosed);
	context->client = ws;
	context->clients++;
}

int createServer(uint16_t port = 0) {
	rtcWsServerConfiguration config;
	std::memset(&config, 0, sizeof(config));
	config.port = port;
	config.bindAddress = "127.0.0.1";
	int server = rtcCreateWebSocketServer(&config, onWsClient);
	if (server > 0)
		rtcSetUserPointer(server, &wsContext);
	return server;
}

} // namespace

TEST(capi, rtcCreateWebSocketServer) {
	int server = createServer();
	CHECK_GT(server, 0);
	int port = rtcGetWebSocketServerPort(server);
	CHECK_GT(port, 0);
	CHECK_LE(port, 65535);

	// Second server on the same port fails to bind
	int clash = createServer(uint16_t(port));
	CHECK_LT(clash, 0);
	CHECK_EQ(rtcDeleteWebSocketServer(server), RTC_ERR_SUCCESS);
}

TEST(capi, rtcCreateWebSocketServer_invalid) {
	rtcWsServerConfiguration config;
	std::memset(&config, 0, sizeof(config));
	CHECK_EQ(rtcCreateWebSocketServer(nullptr, onWsClient), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocketServer(&config, nullptr), RTC_ERR_INVALID);
	config.bindAddress = "not-an-address";
	CHECK_LT(rtcCreateWebSocketServer(&config, onWsClient), 0);
}

TEST(capi, rtcCreateWebSocketServer_tlsAndLimits) {
	rtcWsServerConfiguration config;
	std::memset(&config, 0, sizeof(config));
	config.bindAddress = "127.0.0.1";
	config.enableTls = true; // autogenerated certificate
	config.connectionTimeoutMs = 1000;
	config.maxMessageSize = 1024;
	int server = rtcCreateWebSocketServer(&config, onWsClient);
	CHECK_GT(server, 0);
	CHECK_EQ(rtcDeleteWebSocketServer(server), RTC_ERR_SUCCESS);

	config.certificatePemFile = "/nonexistent/cert.pem";
	config.keyPemFile = "/nonexistent/key.pem";
	config.keyPemPass = "pass";
	CHECK_LT(rtcCreateWebSocketServer(&config, onWsClient), 0);
}

TEST(capi, rtcDeleteWebSocketServer) {
	int server = createServer();
	CHECK_EQ(rtcDeleteWebSocketServer(server), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeleteWebSocketServer(server), RTC_ERR_INVALID);
	CHECK_EQ(rtcGetWebSocketServerPort(server), RTC_ERR_INVALID);
	CHECK(rtcGetUserPointer(server) == nullptr);
	CHECK_EQ(rtcDeleteWebSocketServer(-1), RTC_ERR_INVALID);
}

TEST(capi, rtcGetWebSocketServerPort) {
	CHECK_EQ(rtcGetWebSocketServerPort(-1), RTC_ERR_INVALID);
	int pc = createPeerConnection(true);
	CHECK_EQ(rtcGetWebSocketServerPort(pc), RTC_ERR_INVALID); // wrong kind
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcCreateWebSocket) {
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	const int clientsBefore = wsContext.clients;
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/chat?x=1";
	int ws = rtcCreateWebSocket(url.c_str());
	CHECK_GT(ws, 0);
	rtcSetUserPointer(ws, &wsSide);
	rtcSetMessageCallback(ws, onMessage);
	CHECK(waitFor([&] { return rtcIsOpen(ws) && wsContext.clients > clientsBefore; }));
	int peer = wsContext.client;
	CHECK(waitFor([&] { return rtcIsOpen(peer); }));
	CHECK_EQ(wsContext.server.load(), server);

	// Messages both ways
	CHECK_EQ(rtcSendMessage(ws, "ping", -1), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return wsSide.hasMessage(peer, "t:ping"); }));
	CHECK_EQ(rtcSendMessage(peer, "\x01\x02", 2), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return wsSide.hasMessage(ws, "b:\x01\x02"); }));
	CHECK_GT(rtcMaxMessageSize(ws), 0);

	// Path and remote address of both ends
	checkBufferContract([peer](char *b, int s) { return rtcGetWebSocketPath(peer, b, s); },
	                    "/chat?x=1");
	string remote =
	    readString([peer](char *b, int s) { return rtcGetWebSocketRemoteAddress(peer, b, s); });
	CHECK_EQ(remote.rfind("127.0.0.1:", 0), size_t(0));
	checkBufferContract([peer](char *b, int s) { return rtcGetWebSocketRemoteAddress(peer, b, s); },
	                    remote);
	CHECK_EQ(readString([ws](char *b, int s) { return rtcGetWebSocketRemoteAddress(ws, b, s); }),
	         "127.0.0.1:" + std::to_string(port));

	// Close from the client: the server side gets closed
	const int closedBefore = wsSide.closed;
	CHECK_EQ(rtcClose(ws), RTC_ERR_SUCCESS);
	CHECK(waitFor([&] { return rtcIsClosed(peer) && wsSide.closed > closedBefore; }));
	CHECK_EQ(rtcDeleteWebSocket(ws), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeleteWebSocket(peer), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcDeleteWebSocketServer(server), RTC_ERR_SUCCESS);
}

#if 0 // BUG: rtcCreateWebSocketServer's client callback calls rtcSetUserPointer(wsserver, ...)
      // instead of (ws, ...): the accepted WebSocket does not inherit the server's user pointer
TEST(capi, rtcCreateWebSocketServer_clientInheritsUserPointer) {
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	const int clientsBefore = wsContext.clients;
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/";
	int ws = rtcCreateWebSocket(url.c_str());
	CHECK(waitFor([&] { return wsContext.clients > clientsBefore; }));
	CHECK(wsContext.clientUserPointer.load() == &wsContext); // got nullptr
	rtcDeleteWebSocket(ws);
	rtcDeleteWebSocket(wsContext.client);
	rtcDeleteWebSocketServer(server);
}
#endif

TEST(capi, rtcCreateWebSocket_invalid) {
	// Note: any string matching the URL regex (e.g. "not a url") is accepted as a hostname and
	// resolved asynchronously, so only scheme/empty-host failures are synchronous
	CHECK_EQ(rtcCreateWebSocket("ftp://127.0.0.1/"), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocket("http://127.0.0.1/"), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocket(""), RTC_ERR_INVALID);
	CHECK_LT(rtcCreateWebSocket(nullptr), 0);
}

TEST(capi, rtcCreateWebSocket_connectionRefused) {
	// Find a free port by opening and closing a server
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	rtcDeleteWebSocketServer(server);
	static Side refused;
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/";
	int ws = rtcCreateWebSocket(url.c_str());
	CHECK_GT(ws, 0);
	rtcSetUserPointer(ws, &refused);
	rtcSetErrorCallback(ws, onError);
	rtcSetClosedCallback(ws, onClosed);
	CHECK(waitFor([&] { return rtcIsClosed(ws); }));
	CHECK(!rtcIsOpen(ws));
	CHECK_EQ(rtcGetWebSocketRemoteAddress(ws, nullptr, 0), RTC_ERR_NOT_AVAIL);
	CHECK_EQ(rtcDeleteWebSocket(ws), RTC_ERR_SUCCESS);
}

TEST(capi, rtcCreateWebSocketEx) {
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	const char *protocols[] = {"proto1", "proto2"};
	rtcWsConfiguration config;
	std::memset(&config, 0, sizeof(config));
	config.disableTlsVerification = true;
	config.protocols = protocols;
	config.protocolsCount = 2;
	config.tcpConnectionTimeoutMs = 2000;
	config.connectionTimeoutMs = 2000;
	config.pingIntervalMs = 1000;
	config.maxOutstandingPings = 3;
	config.maxMessageSize = 4096;
	const int clientsBefore = wsContext.clients;
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/ex";
	int ws = rtcCreateWebSocketEx(url.c_str(), &config);
	CHECK_GT(ws, 0);
	CHECK(waitFor([&] { return rtcIsOpen(ws) && wsContext.clients > clientsBefore; }));
	CHECK_EQ(rtcMaxMessageSize(ws), 4096);
	int peer = wsContext.client;
	CHECK_EQ(readString([peer](char *b, int s) { return rtcGetWebSocketPath(peer, b, s); }),
	         string("/ex"));
	rtcDeleteWebSocket(ws);
	rtcDeleteWebSocket(peer);

	// Disabled timeouts and pings (negative values)
	config.protocols = nullptr;
	config.protocolsCount = 0;
	config.tcpConnectionTimeoutMs = -1;
	config.connectionTimeoutMs = -1;
	config.pingIntervalMs = -1;
	config.maxOutstandingPings = -1;
	config.maxMessageSize = -1;
	config.proxyServer = nullptr;
	int ws2 = rtcCreateWebSocketEx(url.c_str(), &config);
	CHECK_GT(ws2, 0);
	CHECK(waitFor([&] { return rtcIsOpen(ws2); }));
	rtcDeleteWebSocket(ws2);
	if (int c = wsContext.client; c != peer)
		rtcDeleteWebSocket(c);
	rtcDeleteWebSocketServer(server);
}

TEST(capi, rtcCreateWebSocketEx_invalid) {
	rtcWsConfiguration config;
	std::memset(&config, 0, sizeof(config));
	CHECK_EQ(rtcCreateWebSocketEx(nullptr, &config), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocketEx("ws://127.0.0.1:1/", nullptr), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocketEx("http://127.0.0.1/", &config), RTC_ERR_INVALID);
	CHECK_EQ(rtcCreateWebSocketEx("", &config), RTC_ERR_INVALID);
	config.proxyServer = "http://127.0.0.1:1";
	int ws = rtcCreateWebSocketEx("ws://127.0.0.1:1/", &config);
	if (ws > 0)
		rtcDeleteWebSocket(ws);
}

TEST(capi, rtcDeleteWebSocket) {
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/";
	int ws = rtcCreateWebSocket(url.c_str());
	CHECK_EQ(rtcDeleteWebSocket(ws), RTC_ERR_SUCCESS); // possibly while connecting
	CHECK_EQ(rtcDeleteWebSocket(ws), RTC_ERR_INVALID);
	CHECK_EQ(rtcSendMessage(ws, "x", 1), RTC_ERR_INVALID);
	CHECK_EQ(rtcDeleteWebSocket(server), RTC_ERR_INVALID); // wrong kind
	CHECK_EQ(rtcDelete(server), RTC_ERR_INVALID);
	int ws2 = rtcCreateWebSocket(url.c_str());
	CHECK_EQ(rtcDelete(ws2), RTC_ERR_SUCCESS); // generic channel delete works for WebSockets
	CHECK_EQ(rtcDeleteWebSocket(ws2), RTC_ERR_INVALID);
	CHECK_EQ(rtcDeleteWebSocket(-1), RTC_ERR_INVALID);
	rtcDeleteWebSocketServer(server);
	std::this_thread::sleep_for(50ms);
	if (int c = wsContext.client.exchange(0))
		rtcDeleteWebSocket(c);
}

TEST(capi, rtcGetWebSocketRemoteAddress) {
	CHECK_EQ(rtcGetWebSocketRemoteAddress(-1, nullptr, 0), RTC_ERR_INVALID);
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "x");
	CHECK_EQ(rtcGetWebSocketRemoteAddress(dc, nullptr, 0), RTC_ERR_INVALID); // wrong kind
	rtcDelete(dc);
	rtcDeletePeerConnection(pc);
}

TEST(capi, rtcGetWebSocketPath) {
	CHECK_EQ(rtcGetWebSocketPath(-1, nullptr, 0), RTC_ERR_INVALID);
	// A client WebSocket that never connected has no path yet
	int server = createServer();
	int port = rtcGetWebSocketServerPort(server);
	rtcDeleteWebSocketServer(server);
	string url = "ws://127.0.0.1:" + std::to_string(port) + "/p";
	int ws = rtcCreateWebSocket(url.c_str());
	int ret = rtcGetWebSocketPath(ws, nullptr, 0);
	CHECK(ret == RTC_ERR_NOT_AVAIL || ret == 3);
	rtcDeleteWebSocket(ws);
}

#endif // RTC_ENABLE_WEBSOCKET

// ---------------------------------------------------------------------------------------------
// Global settings

TEST(capi, rtcSetThreadPoolSize) {
	CHECK_EQ(rtcSetThreadPoolSize(4), RTC_ERR_SUCCESS);
	CHECK_EQ(rtcSetThreadPoolSize(0), RTC_ERR_SUCCESS); // 0 means default
}

TEST(capi, rtcSetSctpSettings) {
	rtcSctpSettings settings;
	std::memset(&settings, 0, sizeof(settings));
	settings.recvBufferSize = 1 << 20;
	settings.sendBufferSize = 1 << 20;
	settings.maxChunksOnQueue = 1000;
	settings.initialCongestionWindow = 10;
	settings.maxBurst = 4;
	settings.congestionControlModule = 1;
	settings.delayedSackTimeMs = 20;
	settings.minRetransmitTimeoutMs = 100;
	settings.maxRetransmitTimeoutMs = 1000;
	settings.initialRetransmitTimeoutMs = 300;
	settings.maxRetransmitAttempts = 5;
	settings.heartbeatIntervalMs = 1000;
	CHECK_EQ(rtcSetSctpSettings(&settings), RTC_ERR_SUCCESS);

	std::memset(&settings, 0xFF, sizeof(settings)); // all -1: disabled / defaults
	CHECK_EQ(rtcSetSctpSettings(&settings), RTC_ERR_SUCCESS);

	std::memset(&settings, 0, sizeof(settings)); // restore defaults
	CHECK_EQ(rtcSetSctpSettings(&settings), RTC_ERR_SUCCESS);
}

#if 0 // BUG: rtcSetSctpSettings(NULL) dereferences the NULL settings pointer (segfault)
TEST(capi, rtcSetSctpSettings_null) { CHECK_EQ(rtcSetSctpSettings(nullptr), RTC_ERR_INVALID); }
#endif

TEST(capi, rtcPreload) {
	rtcPreload();         // true only if the library was not initialized yet
	CHECK(!rtcPreload()); // already initialized
}

#if 0 // BUG: rtcCleanup self-deadlocks: eraseAll() destroys PeerConnections while holding the
      // global mutex, ~PeerConnection fires the state callback which calls getUserPointer() ->
      // lock(mutex)
TEST(capi, rtcCleanup_liveCallbacks) {
	static Side s;
	s.pc = createPeerConnection(true);
	rtcSetUserPointer(s.pc, &s);
	rtcSetStateChangeCallback(s.pc, onState);
	rtcCleanup(); // hangs forever
	CHECK_EQ(s.state.load(), int(RTC_CLOSED));
}
#endif

// Must stay last: destroys every remaining object
TEST(capi, rtcCleanup) {
	// Live peer connections with callbacks would deadlock rtcCleanup (see above), delete them first
	// (channels too: their closed callback may still fire on destruction). Delete every id
	// allocated so far through the regular API, which closes outside the global lock.
	int last = createPeerConnection(true);
	for (int id = 1; id <= last; ++id) {
		rtcDelete(id);
		rtcDeletePeerConnection(id);
#if RTC_ENABLE_WEBSOCKET
		rtcDeleteWebSocketServer(id);
#endif
	}
	gLoopback = nullptr;
	int pc = createPeerConnection(true);
	int dc = rtcCreateDataChannel(pc, "leaked");
	rtcCleanup();
	CHECK_EQ(rtcClosePeerConnection(pc), RTC_ERR_INVALID);
	CHECK_EQ(rtcClose(dc), RTC_ERR_INVALID);
	CHECK(rtcGetUserPointer(pc) == nullptr);
	// The library can be used again after cleanup
	int again = createPeerConnection(true);
	CHECK_GT(again, dc);
	CHECK_EQ(rtcDeletePeerConnection(again), RTC_ERR_SUCCESS);
}
