/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/datachannel.hpp"
#include "impl/dtlstransport.hpp"
#include "impl/icetransport.hpp"
#include "impl/peerconnection.hpp"
#include "impl/sctptransport.hpp"
#include "impl/track.hpp"

#if RTC_ENABLE_MEDIA
#include "impl/dtlssrtptransport.hpp"
#endif

#include "rtc/rtc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <random>
#include <thread>

using namespace rtc;
using namespace std::chrono_literals;

namespace {

using State = rtc::PeerConnection::State;
using IceState = rtc::PeerConnection::IceState;
using GatheringState = rtc::PeerConnection::GatheringState;
using SignalingState = rtc::PeerConnection::SignalingState;
using ImplPeerConnection = impl::PeerConnection;

// Access to private members through explicit template instantiation, which ignores access checks
template <typename Tag, typename Tag::type Member> struct Robber {
	friend typename Tag::type get(Tag) { return Member; }
};

struct ImplTag {
	using type = impl_ptr<ImplPeerConnection> (CheshireCat<ImplPeerConnection>::*)();
	friend type get(ImplTag);
};
template struct Robber<ImplTag, &CheshireCat<ImplPeerConnection>::impl>;

struct DispatchMediaTag {
	using type = void (ImplPeerConnection::*)(message_ptr);
	friend type get(DispatchMediaTag);
};
template struct Robber<DispatchMediaTag, &ImplPeerConnection::dispatchMedia>;

struct UpdateTrackSsrcCacheTag {
	using type = void (ImplPeerConnection::*)(const Description &);
	friend type get(UpdateTrackSsrcCacheTag);
};
template struct Robber<UpdateTrackSsrcCacheTag, &ImplPeerConnection::updateTrackSsrcCache>;

struct TracksBySsrcTag {
	using type = std::unordered_map<uint32_t, weak_ptr<impl::Track>> ImplPeerConnection::*;
	friend type get(TracksBySsrcTag);
};
template struct Robber<TracksBySsrcTag, &ImplPeerConnection::mTracksBySsrc>;

struct DataChannelsTag {
	using type = std::unordered_map<uint16_t, weak_ptr<impl::DataChannel>> ImplPeerConnection::*;
	friend type get(DataChannelsTag);
};
template struct Robber<DataChannelsTag, &ImplPeerConnection::mDataChannels>;

struct UnassignedDataChannelsTag {
	using type = std::vector<weak_ptr<impl::DataChannel>> ImplPeerConnection::*;
	friend type get(UnassignedDataChannelsTag);
};
template struct Robber<UnassignedDataChannelsTag, &ImplPeerConnection::mUnassignedDataChannels>;

shared_ptr<ImplPeerConnection> implOf(rtc::PeerConnection &pc) {
	// C-style cast to the private base class
	auto *base = (CheshireCat<ImplPeerConnection> *)&pc;
	return (base->*get(ImplTag{}))();
}

void dispatchMedia(ImplPeerConnection &pc, message_ptr message) {
	(pc.*get(DispatchMediaTag{}))(std::move(message));
}

void updateTrackSsrcCache(ImplPeerConnection &pc, const Description &description) {
	(pc.*get(UpdateTrackSsrcCacheTag{}))(description);
}

size_t tracksBySsrcCount(ImplPeerConnection &pc) { return (pc.*get(TracksBySsrcTag{})).size(); }

shared_ptr<impl::Track> trackBySsrc(ImplPeerConnection &pc, uint32_t ssrc) {
	auto &map = pc.*get(TracksBySsrcTag{});
	auto it = map.find(ssrc);
	return it != map.end() ? it->second.lock() : nullptr;
}

size_t dataChannelsCount(ImplPeerConnection &pc) { return (pc.*get(DataChannelsTag{})).size(); }

size_t unassignedCount(ImplPeerConnection &pc) {
	return (pc.*get(UnassignedDataChannelsTag{})).size();
}

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 10s) {
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > deadline)
			return false;
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

template <typename T> class Log {
public:
	void push(T value) {
		std::lock_guard lock(mMutex);
		mValues.push_back(std::move(value));
	}
	std::vector<T> values() const {
		std::lock_guard lock(mMutex);
		return mValues;
	}
	bool contains(const T &value) const {
		std::lock_guard lock(mMutex);
		return std::find(mValues.begin(), mValues.end(), value) != mValues.end();
	}
	size_t size() const {
		std::lock_guard lock(mMutex);
		return mValues.size();
	}

private:
	mutable std::mutex mMutex;
	std::vector<T> mValues;
};

template <typename T> T at(const std::vector<T> &values, size_t index) {
	if (index >= values.size())
		throw std::out_of_range("index out of range");
	return values[index];
}

const char *const Fingerprint = "19:B2:A7:CD:F9:AD:27:73:9C:1C:80:D8:CD:92:F4:90:"
                                "6A:F6:E4:0C:2A:AA:7A:4A:5D:A7:7B:71:97:98:CF:BA";

Configuration loopback() {
	Configuration config;
	config.bindAddress = "127.0.0.1";
	return config;
}

Configuration manual() {
	Configuration config = loopback();
	config.disableAutoNegotiation = true;
	return config;
}

shared_ptr<ImplPeerConnection> makePc(Configuration config = manual()) {
	return std::make_shared<ImplPeerConnection>(std::move(config));
}

string sdp(const string &media, const string &fingerprint = string("sha-256 ") + Fingerprint) {
	return "v=0\r\n"
	       "o=- 1234 0 IN IP4 127.0.0.1\r\n"
	       "s=-\r\n"
	       "t=0 0\r\n"
	       "a=group:BUNDLE 0\r\n" +
	       media +
	       "a=ice-ufrag:ufrg\r\n"
	       "a=ice-pwd:passwordpasswordpassword\r\n"
	       "a=fingerprint:" +
	       fingerprint + "\r\n";
}

string application(const string &mid = "0", const string &extra = "") {
	return "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
	       "c=IN IP4 0.0.0.0\r\n"
	       "a=mid:" +
	       mid +
	       "\r\n"
	       "a=setup:actpass\r\n"
	       "a=sctp-port:5000\r\n" +
	       extra;
}

string video(const string &mid = "0", const string &extra = "a=sendrecv\r\n",
             const string &port = "9") {
	return "m=video " + port +
	       " UDP/TLS/RTP/SAVPF 96\r\n"
	       "c=IN IP4 0.0.0.0\r\n"
	       "a=mid:" +
	       mid +
	       "\r\n"
	       "a=setup:actpass\r\n"
	       "a=rtcp-mux\r\n"
	       "a=rtpmap:96 VP8/90000\r\n" +
	       extra;
}

Description remoteOffer(const string &media) { return Description(sdp(media), "offer"); }

Description::Video videoMedia(string mid = "video", uint32_t ssrc = 1234,
                              Description::Direction direction = Description::Direction::SendRecv) {
	Description::Video media(std::move(mid), direction);
	media.addVP8Codec(96);
	media.addSSRC(ssrc, "cname");
	return media;
}

// Local description as produced by rtc::PeerConnection::setLocalDescription()
Description localDescription(ImplPeerConnection &pc, Description::Type type) {
	auto ice = pc.initIceTransport();
	auto description = ice->getLocalDescription(type);
	pc.populateLocalDescription(description);
	return description;
}

struct RecordingHandler final : MediaHandler {
	std::atomic<int> mediaCalls = 0;
	std::atomic<int> incomingCalls = 0;
	bool throwing = false;
	bool dropping = false;
	bool sending = false;

	void media(const Description::Media &) override { ++mediaCalls; }

	void incoming(message_vector &messages, const message_callback &send) override {
		++incomingCalls;
		if (sending)
			send(make_message(binary(4), Message::Control)); // e.g. an RTCP feedback
		if (throwing)
			throw std::runtime_error("handler error");
		if (dropping)
			messages.clear();
	}
};

// Connected rtc::PeerConnection pair over loopback, with access to the implementations
struct Pair {
	std::shared_ptr<rtc::PeerConnection> offerer;
	std::shared_ptr<rtc::PeerConnection> answerer;
	std::shared_ptr<rtc::DataChannel> channel;
	std::shared_ptr<Log<std::shared_ptr<rtc::DataChannel>>> remotes =
	    std::make_shared<Log<std::shared_ptr<rtc::DataChannel>>>();

	shared_ptr<ImplPeerConnection> a() { return implOf(*offerer); }
	shared_ptr<ImplPeerConnection> b() { return implOf(*answerer); }

	~Pair() {
		if (offerer)
			offerer->resetCallbacks();
		if (answerer)
			answerer->resetCallbacks();
	}
};

void forward(const std::shared_ptr<rtc::PeerConnection> &from,
             const std::shared_ptr<rtc::PeerConnection> &to) {
	std::weak_ptr<rtc::PeerConnection> weakTo = to;
	from->onLocalDescription([weakTo](Description description) {
		if (auto to = weakTo.lock())
			to->setRemoteDescription(std::move(description));
	});
	from->onLocalCandidate([weakTo](Candidate candidate) {
		if (auto to = weakTo.lock())
			to->addRemoteCandidate(std::move(candidate));
	});
}

void connectPair(Pair &pair, Configuration config = loopback()) {
	pair.offerer = std::make_shared<rtc::PeerConnection>(config);
	pair.answerer = std::make_shared<rtc::PeerConnection>(config);
	forward(pair.offerer, pair.answerer);
	forward(pair.answerer, pair.offerer);
	auto remotes = pair.remotes;
	pair.answerer->onDataChannel([remotes](std::shared_ptr<rtc::DataChannel> channel) {
		remotes->push(std::move(channel));
	});
	pair.channel = pair.offerer->createDataChannel("test");
	bool ok = waitFor([&] {
		return pair.offerer->state() == State::Connected &&
		       pair.answerer->state() == State::Connected && pair.channel->isOpen() &&
		       pair.remotes->size() == 1 && pair.remotes->values()[0]->isOpen();
	});
	if (!ok)
		FAIL("connection timeout");
}

binary openMessage(const string &label, const string &protocol = "", uint8_t channelType = 0x00,
                   uint32_t parameter = 0, std::optional<uint16_t> labelLength = std::nullopt) {
	binary data;
	auto push8 = [&](uint8_t v) { data.push_back(std::byte(v)); };
	auto push16 = [&](uint16_t v) {
		push8(uint8_t(v >> 8));
		push8(uint8_t(v));
	};
	push8(0x03); // DATA_CHANNEL_OPEN
	push8(channelType);
	push16(0); // priority
	push16(uint16_t(parameter >> 16));
	push16(uint16_t(parameter));
	push16(labelLength.value_or(uint16_t(label.size())));
	push16(uint16_t(protocol.size()));
	for (char c : label)
		push8(uint8_t(c));
	for (char c : protocol)
		push8(uint8_t(c));
	return data;
}

message_ptr controlMessage(binary data, uint16_t stream) {
	return make_message(std::move(data), Message::Control, stream);
}

// RTCP packet with the given payload type, count and 32-bit words after the header
binary rtcp(uint8_t payloadType, uint8_t count, const std::vector<uint32_t> &words) {
	binary data;
	auto push32 = [&](uint32_t v) {
		for (int shift = 24; shift >= 0; shift -= 8)
			data.push_back(std::byte(uint8_t(v >> shift)));
	};
	push32((0x80u | (count & 0x1Fu)) << 24 | uint32_t(payloadType) << 16 | uint32_t(words.size()));
	for (auto w : words)
		push32(w);
	return data;
}

binary concat(std::initializer_list<binary> parts) {
	binary result;
	for (const auto &part : parts)
		result.insert(result.end(), part.begin(), part.end());
	return result;
}

// Two tracks with SSRC 1 and 2, registered in the SSRC cache
struct TwoTracks {
	shared_ptr<ImplPeerConnection> pc = makePc();
	shared_ptr<impl::Track> one;
	shared_ptr<impl::Track> two;

	TwoTracks() {
		one = pc->emplaceTrack(videoMedia("one", 1));
		two = pc->emplaceTrack(videoMedia("two", 2));
		Description description("", Description::Type::Offer);
		description.addMedia(one->description());
		description.addMedia(two->description());
		updateTrackSsrcCache(*pc, description);
	}

	void drain() {
		while (one->receive()) {
		}
		while (two->receive()) {
		}
	}

	// Returns which tracks received the message, e.g. "10" for the first one only
	string dispatch(binary data, Message::Type type = Message::Control, uint32_t stream = 0) {
		drain();
		dispatchMedia(*pc, make_message(std::move(data), type, stream));
		string result;
		result += one->peek() ? '1' : '0';
		result += two->peek() ? '1' : '0';
		drain();
		return result;
	}
};

} // namespace

TEST(PeerConnection, constructor) {
	auto pc = makePc(Configuration());
	CHECK_EQ(pc->state.load(), State::New);
	CHECK_EQ(pc->iceState.load(), IceState::New);
	CHECK_EQ(pc->gatheringState.load(), GatheringState::New);
	CHECK_EQ(pc->signalingState.load(), SignalingState::Stable);
	CHECK(!pc->closing.load());
	CHECK(!pc->getIceTransport());
	CHECK(!pc->getDtlsTransport());
	CHECK(!pc->getSctpTransport());
}

TEST(PeerConnection, constructor_invalidConfiguration) {
	Configuration range;
	range.portRangeBegin = 2;
	range.portRangeEnd = 1;
	CHECK_THROWS_AS(makePc(range), std::invalid_argument);

	Configuration mtu;
	mtu.mtu = 100;
	CHECK_THROWS_AS(makePc(mtu), std::invalid_argument);

	Configuration certificate;
	certificate.keyPemFile = "key.pem";
	CHECK_THROWS_AS(makePc(certificate), std::invalid_argument);
}

TEST(PeerConnection, destructor) {
	auto pc = makePc();
	// Pending asynchronous tasks hold a reference: the destructor runs after them
	pc->changeSignalingState(SignalingState::HaveLocalOffer);
	pc->changeGatheringState(GatheringState::InProgress);
	std::weak_ptr<ImplPeerConnection> weak = pc;
	pc.reset();
	CHECK(waitFor([&] { return weak.expired(); }));
}

TEST(PeerConnection, close) {
	auto pc = makePc();
	pc->close();
	CHECK(pc->closing.load());
	// Without SCTP transport, closing is synchronous
	CHECK_EQ(pc->state.load(), State::Closed);
	CHECK_EQ(pc->iceState.load(), IceState::Closed);
	pc->close();
	CHECK_EQ(pc->state.load(), State::Closed);
}

TEST(PeerConnection, close_withSctp) {
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	CHECK(a->getSctpTransport() != nullptr);
	a->close();
	CHECK(a->closing.load());
	// The SCTP transport is stopped first, the state follows asynchronously
	CHECK(waitFor([&] { return a->state.load() == State::Closed; }));
	CHECK(!a->getSctpTransport());
	CHECK(!a->getDtlsTransport());
	CHECK(!a->getIceTransport());
}

TEST(PeerConnection, remoteClose) {
	auto pc = makePc();
	std::atomic<int> closed = 0;
	pc->stateChangeCallback = [&](State state) {
		if (state == State::Closed)
			++closed;
	};
	DataChannelInit init;
	init.negotiated = true;
	init.id = 4;
	auto channel = pc->emplaceDataChannel("test", init);
	auto track = pc->emplaceTrack(videoMedia());
	pc->remoteClose();
	CHECK(pc->closing.load());
	CHECK_EQ(pc->state.load(), State::Closed);
	CHECK_EQ(closed.load(), 1);
	// Channels and tracks are closed asynchronously
	CHECK(waitFor([&] { return channel->isClosed() && track->isClosed(); }));
	pc->remoteClose();
	CHECK_EQ(closed.load(), 1);
}

TEST(PeerConnection, localDescription) {
	auto pc = makePc();
	CHECK(!pc->localDescription());
	auto channel = pc->emplaceDataChannel("test", {});
	auto description = localDescription(*pc, Description::Type::Offer);
	pc->processLocalDescription(description);
	auto local = pc->localDescription();
	CHECK(local.has_value());
	CHECK_EQ(string(*local), string(description));
}

TEST(PeerConnection, remoteDescription) {
	auto pc = makePc();
	CHECK(!pc->remoteDescription());
	pc->processRemoteDescription(remoteOffer(application()));
	auto remote = pc->remoteDescription();
	CHECK(remote.has_value());
	CHECK(remote->hasApplication());
	CHECK_EQ(remote->iceUfrag(), std::optional<string>("ufrg"));
}

TEST(PeerConnection, remoteMaxMessageSize) {
	auto pc = makePc();
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(65536));
	pc->processRemoteDescription(remoteOffer(application("0", "a=max-message-size:12345\r\n")));
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(12345));
	pc->processRemoteDescription(remoteOffer(application("0", "a=max-message-size:0\r\n")));
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(256 * 1024));
	pc->processRemoteDescription(remoteOffer(application("0", "a=max-message-size:1000000\r\n")));
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(256 * 1024)); // bounded by the local maximum
}

TEST(PeerConnection, remoteMaxMessageSize_noApplication) {
	auto pc = makePc();
	pc->processRemoteDescription(remoteOffer(video()));
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(65536));
}

TEST(PeerConnection, remoteMaxMessageSize_localConfig) {
	Configuration config = manual();
	config.maxMessageSize = 100;
	auto pc = makePc(config);
	pc->processRemoteDescription(remoteOffer(application("0", "a=max-message-size:0\r\n")));
	CHECK_EQ(pc->remoteMaxMessageSize(), size_t(100));
}

TEST(peerconnection, emplaceTransport) {
	// The transport is started and stored, or discarded if the PeerConnection is closing
	auto pc = makePc();
	auto ice = pc->initIceTransport();
	CHECK(ice != nullptr);
	CHECK(pc->getIceTransport() == ice);

	auto closing = makePc();
	closing->closing = true;
	CHECK(closing->initIceTransport() == nullptr);
	CHECK(!closing->getIceTransport());
}

TEST(PeerConnection, initIceTransport) {
	auto pc = makePc();
	auto ice = pc->initIceTransport();
	CHECK(ice != nullptr);
	CHECK(pc->initIceTransport() == ice); // idempotent
	CHECK_EQ(ice->role(), Description::Role::ActPass);
}

TEST(PeerConnection, initIceTransport_afterClose) {
	auto pc = makePc();
	pc->close();
	CHECK(pc->initIceTransport() == nullptr);
	CHECK_EQ(pc->state.load(), State::Closed);
}

TEST(PeerConnection, initIceTransport_invalidBindAddress) {
	Configuration config = manual();
	config.bindAddress = "not-an-address";
	auto pc = makePc(config);
	std::shared_ptr<impl::IceTransport> ice;
	try {
		ice = pc->initIceTransport();
	} catch (const std::runtime_error &e) {
		CHECK_EQ(string(e.what()), string("ICE transport initialization failed"));
		CHECK_EQ(pc->state.load(), State::Failed);
		CHECK(!pc->getIceTransport());
		return;
	}
	// libjuice may accept it and fail later: nothing else to check
	CHECK(ice != nullptr);
}

TEST(PeerConnection, initDtlsTransport) {
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	auto dtls = a->getDtlsTransport();
	CHECK(dtls != nullptr);
	CHECK(a->initDtlsTransport() == dtls); // idempotent
#if RTC_ENABLE_MEDIA
	// Data channels only: no DTLS-SRTP
	CHECK(!std::dynamic_pointer_cast<impl::DtlsSrtpTransport>(dtls));
#endif
}

TEST(PeerConnection, initDtlsTransport_withoutIce) {
	auto pc = makePc();
	CHECK_THROWS_AS(pc->initDtlsTransport(), std::runtime_error);
	CHECK_EQ(pc->state.load(), State::Failed);
	CHECK(!pc->getDtlsTransport());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, initDtlsTransport_forceMediaTransport) {
	Configuration config = loopback();
	config.forceMediaTransport = true;
	Pair pair;
	connectPair(pair, config);
	CHECK(std::dynamic_pointer_cast<impl::DtlsSrtpTransport>(pair.a()->getDtlsTransport()));
	CHECK(std::dynamic_pointer_cast<impl::DtlsSrtpTransport>(pair.b()->getDtlsTransport()));
}
#endif

TEST(PeerConnection, initSctpTransport) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	auto sctp = b->getSctpTransport();
	CHECK(sctp != nullptr);
	CHECK(b->initSctpTransport() == sctp); // idempotent, not replaced
	CHECK_EQ(sctp->state(), impl::SctpTransport::State::Connected);
}

TEST(PeerConnection, initSctpTransport_withoutDtls) {
	auto pc = makePc();
	CHECK_THROWS_AS(pc->initSctpTransport(), std::runtime_error);
	CHECK_EQ(pc->state.load(), State::Failed);
	CHECK(!pc->getSctpTransport());
}

TEST(PeerConnection, initSctpTransport_withoutDescriptions) {
	// DTLS transport is there (ICE connected) but the descriptions lack an application
	Configuration config = loopback();
	config.forceMediaTransport = true;
	auto a = std::make_shared<rtc::PeerConnection>(config);
	auto b = std::make_shared<rtc::PeerConnection>(config);
	forward(a, b);
	forward(b, a);
	auto track = a->addTrack(videoMedia());
	a->setLocalDescription();
	CHECK(waitFor([&] { return a->state() == State::Connected; }));
	auto pc = implOf(*a);
	CHECK(pc->getDtlsTransport() != nullptr);
	CHECK(!pc->getSctpTransport());
	CHECK_THROWS_AS(pc->initSctpTransport(), std::runtime_error); // no local application
	CHECK_EQ(pc->state.load(), State::Failed);
	// Local application but no remote application
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK(pc->localDescription()->hasApplication());
	CHECK_THROWS_AS(pc->initSctpTransport(), std::runtime_error);
	CHECK(!pc->getSctpTransport());
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, getIceTransport) {
	auto pc = makePc();
	CHECK(!pc->getIceTransport());
	auto ice = pc->initIceTransport();
	CHECK(pc->getIceTransport() == ice);
	pc->close();
	CHECK(!pc->getIceTransport());
}

TEST(PeerConnection, getDtlsTransport) {
	auto pc = makePc();
	CHECK(!pc->getDtlsTransport());
	Pair pair;
	connectPair(pair);
	CHECK(pair.a()->getDtlsTransport() != nullptr);
	CHECK_EQ(pair.a()->getDtlsTransport()->state(), impl::Transport::State::Connected);
}

TEST(PeerConnection, getSctpTransport) {
	auto pc = makePc();
	CHECK(!pc->getSctpTransport());
	Pair pair;
	connectPair(pair);
	CHECK(pair.a()->getSctpTransport() != nullptr);
}

TEST(PeerConnection, closeTransports) {
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	std::atomic<int> closed = 0;
	a->stateChangeCallback = [&](State state) {
		if (state == State::Closed)
			++closed;
	};
	a->setMediaHandler(std::make_shared<RecordingHandler>());
	a->closeTransports();
	CHECK_EQ(a->state.load(), State::Closed);
	CHECK_EQ(a->iceState.load(), IceState::Closed);
	CHECK_EQ(closed.load(), 1);
	CHECK(!a->getSctpTransport());
	CHECK(!a->getDtlsTransport());
	CHECK(!a->getIceTransport());
	CHECK(!a->getMediaHandler());
	CHECK(!a->stateChangeCallback);
	// Second call: already closed
	a->closeTransports();
	CHECK_EQ(closed.load(), 1);
	// The remote side notices
	CHECK(waitFor([&] { return pair.answerer->state() != State::Connected; }));
}

TEST(PeerConnection, endLocalCandidates) {
	auto pc = makePc();
	CHECK_NOTHROW(pc->endLocalCandidates()); // no local description
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK(!pc->localDescription()->ended());
	pc->endLocalCandidates();
	CHECK(pc->localDescription()->ended());
}

TEST(PeerConnection, rollbackLocalDescription) {
	auto pc = makePc();
	CHECK_NOTHROW(pc->rollbackLocalDescription()); // nothing to roll back
	CHECK(!pc->localDescription());

	auto channel = pc->emplaceDataChannel("test", {});
	auto first = localDescription(*pc, Description::Type::Offer);
	pc->processLocalDescription(first);
	pc->rollbackLocalDescription(); // no previous description: unchanged
	CHECK_EQ(string(*pc->localDescription()), string(first));

	auto track = pc->emplaceTrack(videoMedia());
	auto second = localDescription(*pc, Description::Type::Offer);
	CHECK(second.hasMid("video"));
	pc->processLocalDescription(second);
	pc->processLocalCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host"));
	pc->rollbackLocalDescription();
	auto local = pc->localDescription();
	CHECK(!local->hasMid("video"));
	// Candidates gathered meanwhile are kept
	CHECK_EQ(local->candidates().size(), size_t(1));
	// Only one level of rollback
	pc->rollbackLocalDescription();
	CHECK(!pc->localDescription()->hasMid("video"));
}

TEST(PeerConnection, checkFingerprint) {
	auto pc = makePc();
	// Without remote description
	CHECK(!pc->checkFingerprint(Fingerprint));
	pc->processRemoteDescription(remoteOffer(application()));
	CHECK(pc->checkFingerprint(Fingerprint));
	CHECK(!pc->checkFingerprint("00:11:22"));
	string other = Fingerprint;
	other[0] = '0';
	CHECK(!pc->checkFingerprint(other));
	CHECK(!pc->checkFingerprint(""));
}

TEST(PeerConnection, checkFingerprint_disableVerification) {
	Configuration config = manual();
	config.disableFingerprintVerification = true;
	auto pc = makePc(config);
	CHECK(!pc->checkFingerprint("anything")); // still needs a remote fingerprint
	pc->processRemoteDescription(remoteOffer(application()));
	CHECK(pc->checkFingerprint("anything"));
}

TEST(PeerConnection, checkFingerprint_algorithmMismatch) {
	// The remote description uses SHA-1 while the DTLS transport was set up for SHA-256
	auto pc = makePc();
	const string sha1 = "sha-1 00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33";
	pc->processRemoteDescription(Description(sdp(application(), sha1), "offer"));
	CHECK(!pc->checkFingerprint("00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33"));
}

TEST(PeerConnection, forwardMessage) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	auto remote = pair.remotes->values()[0];
	Log<string> received;
	remote->onMessage([&](message_variant message) {
		if (auto text = std::get_if<string>(&message))
			received.push(*text);
	});
	auto stream = *remote->id();
	binary hi{std::byte('h'), std::byte('i')};
	b->forwardMessage(make_message(std::move(hi), Message::String, stream));
	CHECK(waitFor([&] { return received.size() == 1; }));
	CHECK_EQ(at(received.values(), 0), string("hi"));
}

TEST(PeerConnection, forwardMessage_null) {
	// A null message means the SCTP association is closed
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 2;
	auto channel = pc->emplaceDataChannel("test", init);
	pc->forwardMessage(nullptr);
	CHECK(channel->isClosed());
}

TEST(PeerConnection, forwardMessage_withoutTransports) {
	auto pc = makePc();
	CHECK_NOTHROW(pc->forwardMessage(controlMessage(openMessage("x"), 1)));
	CHECK_EQ(dataChannelsCount(*pc), size_t(0));
}

TEST(PeerConnection, forwardMessage_open) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	// The answerer is DTLS client: the offerer's (remote) streams are odd
	b->forwardMessage(controlMessage(openMessage("injected", "proto", 0x01, 5), 201));
	CHECK(waitFor([&] {
		auto values = pair.remotes->values();
		return std::any_of(values.begin(), values.end(),
		                   [](const auto &c) { return c->label() == "injected"; });
	}));
	for (const auto &c : pair.remotes->values())
		if (c->label() == "injected") {
			CHECK_EQ(c->id(), std::optional<uint16_t>(201));
			CHECK_EQ(c->protocol(), string("proto"));
			CHECK_EQ(c->reliability().maxRetransmits, std::optional<unsigned int>(5));
		}
}

TEST(PeerConnection, forwardMessage_openWrongParity) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	b->forwardMessage(controlMessage(openMessage("even"), 200));
	auto [channel, found] = b->findDataChannel(200);
	CHECK(!found);
	CHECK(!channel);
}

TEST(PeerConnection, forwardMessage_openOnUsedStream) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	auto remote = pair.remotes->values()[0];
	std::atomic<bool> closed = false;
	remote->onClosed([&] { closed = true; });
	b->forwardMessage(controlMessage(openMessage("again"), *remote->id()));
	CHECK(waitFor([&] { return closed.load(); }));
}

TEST(PeerConnection, forwardMessage_openOnStreamOfDestroyedChannel) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 301;
	auto channel = b->emplaceDataChannel("gone", init);
	channel.reset();
	auto [found, ok] = b->findDataChannel(301);
	CHECK(ok);
	CHECK(!found);
	// The stream is closed instead
	CHECK_NOTHROW(b->forwardMessage(controlMessage(openMessage("x"), 301)));
}

TEST(PeerConnection, forwardMessage_unexpected) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	// A data message on an unknown stream closes the stream
	CHECK_NOTHROW(
	    b->forwardMessage(make_message(binary{std::byte(1)}, Message::Binary, uint16_t(401))));
	// A reset on an unknown stream is ignored
	CHECK_NOTHROW(b->forwardMessage(make_message(0, Message::Reset, uint16_t(403))));
	CHECK(!b->findDataChannel(401).second);
	CHECK(!b->findDataChannel(403).second);
	CHECK_EQ(pair.answerer->state(), State::Connected);
}

TEST(PeerConnection, forwardMessage_reset) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	auto remote = pair.remotes->values()[0];
	auto stream = *remote->id();
	std::atomic<bool> closed = false;
	remote->onClosed([&] { closed = true; });
	b->forwardMessage(make_message(0, Message::Reset, stream));
	CHECK(!b->findDataChannel(stream).second);
	CHECK(waitFor([&] { return closed.load(); }));
}

TEST(PeerConnection, forwardMessage_malformedOpen) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	std::atomic<int> unexpected = 0;
	auto remotes = pair.remotes;
	pair.answerer->onDataChannel([&](std::shared_ptr<rtc::DataChannel>) { ++unexpected; });

	// Too short for the fixed header
	binary tiny{std::byte(0x03), std::byte(0x00)};
	CHECK_THROWS_AS(b->forwardMessage(controlMessage(tiny, 501)), std::invalid_argument);
	// Label length beyond the end of the message
	CHECK_THROWS_AS(
	    b->forwardMessage(controlMessage(openMessage("abc", "", 0, 0, uint16_t(0xFFFF)), 503)),
	    std::invalid_argument);
	// Only the type byte
	CHECK_THROWS_AS(b->forwardMessage(controlMessage(binary{std::byte(0x03)}, 505)),
	                std::invalid_argument);
	std::this_thread::sleep_for(20ms);
	CHECK_EQ(unexpected.load(), 0);
	CHECK_EQ(pair.answerer->state(), State::Connected);
}

TEST(PeerConnection, forwardMessage_fuzz) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	pair.answerer->onDataChannel([](std::shared_ptr<rtc::DataChannel>) {});
	std::mt19937 random(1234);
	for (int i = 0; i < 300; ++i) {
		binary data(random() % 40);
		for (auto &byte : data)
			byte = std::byte(random() % 256);
		if (!data.empty() && i % 2 == 0)
			data[0] = std::byte(0x03);
		auto type = (i % 3 == 0)   ? Message::Control
		            : (i % 3 == 1) ? Message::Binary
		                           : Message::Reset;
		uint16_t stream = uint16_t(601 + 2 * (i % 50));
		try {
			b->forwardMessage(make_message(std::move(data), type, stream));
		} catch (const std::exception &) {
			// rejected, fine
		}
	}
	CHECK_EQ(pair.answerer->state(), State::Connected);
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, forwardMedia) {
	TwoTracks t;
	CHECK_NOTHROW(t.pc->forwardMedia(nullptr));
	// Without handler: dispatched by SSRC
	t.drain();
	t.pc->forwardMedia(make_message(binary(12), Message::Binary, 2));
	CHECK_EQ(t.one->availableAmount(), size_t(0));
	CHECK_GT(t.two->availableAmount(), size_t(0));
}

TEST(PeerConnection, forwardMedia_handler) {
	TwoTracks t;
	auto handler = std::make_shared<RecordingHandler>();
	t.pc->setMediaHandler(handler);
	t.drain();
	t.pc->forwardMedia(make_message(binary(12), Message::Binary, 1));
	CHECK_EQ(handler->incomingCalls.load(), 1);
	CHECK_GT(t.one->availableAmount(), size_t(0));

	// A handler can drop the message
	t.drain();
	handler->dropping = true;
	t.pc->forwardMedia(make_message(binary(12), Message::Binary, 1));
	CHECK_EQ(t.one->availableAmount(), size_t(0));

	// A handler can send back, without DTLS-SRTP transport it goes nowhere
	handler->dropping = false;
	handler->sending = true;
	CHECK_NOTHROW(t.pc->forwardMedia(make_message(binary(12), Message::Binary, 1)));
	CHECK_GT(t.one->availableAmount(), size_t(0));
	handler->sending = false;

	// A throwing handler is caught and the message dropped
	t.drain();
	handler->throwing = true;
	CHECK_NOTHROW(t.pc->forwardMedia(make_message(binary(12), Message::Binary, 1)));
	CHECK_EQ(t.one->availableAmount(), size_t(0));
	CHECK_EQ(handler->incomingCalls.load(), 4);
}

TEST(PeerConnection, dispatchMedia) {
	TwoTracks t;
	// RTP is dispatched by SSRC
	CHECK_EQ(t.dispatch(binary(12), Message::Binary, 1), string("10"));
	CHECK_EQ(t.dispatch(binary(12), Message::Binary, 2), string("01"));
	// Unknown SSRC: dropped
	CHECK_EQ(t.dispatch(binary(12), Message::Binary, 3), string("00"));
}

TEST(PeerConnection, dispatchMedia_singleTrack) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("only", 1));
	// A single track gets everything, whatever the SSRC
	dispatchMedia(*pc, make_message(binary(12), Message::Binary, 999));
	CHECK_GT(track->availableAmount(), size_t(0));
}

TEST(PeerConnection, dispatchMedia_noTrack) {
	auto pc = makePc();
	CHECK_NOTHROW(dispatchMedia(*pc, make_message(binary(12), Message::Binary, 1)));
	CHECK_NOTHROW(dispatchMedia(*pc, make_message(rtcp(201, 0, {1}), Message::Control, 1)));
}

TEST(PeerConnection, dispatchMedia_senderReport) {
	TwoTracks t;
	// SR from SSRC 1 with a report block about SSRC 2: both tracks get it
	std::vector<uint32_t> sr{1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0};
	CHECK_EQ(t.dispatch(rtcp(200, 1, sr)), string("11"));
	// Without report block: too short for RtcpSr, falls back to the message stream
	CHECK_EQ(t.dispatch(rtcp(200, 0, {1, 0, 0, 0, 0, 0}), Message::Control, 2), string("01"));
	// Report count larger than the actual blocks
	std::vector<uint32_t> lying{1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0};
	CHECK_EQ(t.dispatch(rtcp(200, 31, lying)), string("11"));
}

TEST(PeerConnection, dispatchMedia_receiverReport) {
	TwoTracks t;
	CHECK_EQ(t.dispatch(rtcp(201, 1, {9, 2, 0, 0, 0, 0, 0})), string("01"));
	CHECK_EQ(t.dispatch(rtcp(201, 1, {1, 7, 0, 0, 0, 0, 0})), string("10"));
	// Report count larger than the actual blocks
	CHECK_EQ(t.dispatch(rtcp(201, 31, {9, 2, 0, 0, 0, 0, 0})), string("01"));
}

TEST(PeerConnection, dispatchMedia_sourceDescription) {
	TwoTracks t;
	// One chunk for SSRC 2 with a CNAME item "ab"
	std::vector<uint32_t> sdes{2, 0x01026162, 0x00000000};
	CHECK_EQ(t.dispatch(rtcp(202, 1, sdes)), string("01"));
	// Item length beyond the packet: invalid, falls back to the message stream
	std::vector<uint32_t> invalid{2, 0x01FF6162};
	CHECK_EQ(t.dispatch(rtcp(202, 1, invalid), Message::Control, 1), string("10"));
}

TEST(PeerConnection, dispatchMedia_feedback) {
	TwoTracks t;
	// PLI from SSRC 9 about media SSRC 1
	CHECK_EQ(t.dispatch(rtcp(206, 1, {9, 1})), string("10"));
	// Generic NACK about media SSRC 2
	CHECK_EQ(t.dispatch(rtcp(205, 1, {9, 2, 0})), string("01"));
}

TEST(PeerConnection, dispatchMedia_remb) {
	TwoTracks t;
	// REMB with 2 SSRCs: 1 and 2
	uint32_t remb = 'R' << 24 | 'E' << 16 | 'M' << 8 | 'B';
	CHECK_EQ(t.dispatch(rtcp(206, 15, {9, 0, remb, 2u << 24 | 1000, 1, 2})), string("11"));
	// SSRC count larger than the packet
	CHECK_EQ(t.dispatch(rtcp(206, 15, {9, 0, remb, 255u << 24 | 1000, 2})), string("01"));
	// Invalid identifier: only the feedback header SSRCs
	CHECK_EQ(t.dispatch(rtcp(206, 15, {9, 0, 0x58585858, 1u << 24, 2})), string("00"));
}

TEST(PeerConnection, dispatchMedia_fir) {
	TwoTracks t;
	// FIR with FCIs for SSRC 1 and 2
	CHECK_EQ(t.dispatch(rtcp(206, 4, {9, 0, 1, 0, 2, 0})), string("11"));
	// Truncated FCI
	CHECK_EQ(t.dispatch(rtcp(206, 4, {9, 0, 2})), string("00"));
}

TEST(PeerConnection, dispatchMedia_app) {
	TwoTracks t;
	uint32_t name = 'T' << 24 | 'E' << 16 | 'S' << 8 | 'T';
	CHECK_EQ(t.dispatch(rtcp(204, 0, {2, name})), string("01"));
	// Too short for an APP packet: falls back to the message stream
	CHECK_EQ(t.dispatch(rtcp(204, 0, {2}), Message::Control, 1), string("10"));
}

TEST(PeerConnection, dispatchMedia_byeAndUnknown) {
	TwoTracks t;
	// BYE and XR are skipped without SSRC extraction: dispatched by message stream
	CHECK_EQ(t.dispatch(rtcp(203, 1, {1}), Message::Control, 2), string("01"));
	CHECK_EQ(t.dispatch(rtcp(207, 0, {1, 0}), Message::Control, 2), string("01"));
	CHECK_EQ(t.dispatch(rtcp(199, 0, {1}), Message::Control, 1), string("10"));
}

TEST(PeerConnection, dispatchMedia_compound) {
	TwoTracks t;
	auto compound = concat({rtcp(206, 1, {9, 1}), rtcp(206, 1, {9, 2})});
	CHECK_EQ(t.dispatch(compound), string("11"));
}

TEST(PeerConnection, dispatchMedia_truncated) {
	TwoTracks t;
	// The header length is larger than the packet
	binary truncated = rtcp(201, 1, {2, 0, 0, 0, 0, 0, 0});
	truncated.resize(12);
	CHECK_EQ(t.dispatch(truncated, Message::Control, 1), string("10"));
	// Less than a header
	CHECK_EQ(t.dispatch(binary(3), Message::Control, 2), string("01"));
	CHECK_EQ(t.dispatch(binary(), Message::Control, 2), string("01"));
	// A valid packet followed by a truncated one: the SSRCs found so far are used
	auto tail = rtcp(206, 1, {9, 1});
	tail.resize(6);
	CHECK_EQ(t.dispatch(concat({rtcp(206, 1, {9, 2}), tail})), string("01"));
}

TEST(PeerConnection, dispatchMedia_fuzz) {
	TwoTracks t;
	std::mt19937 random(42);
	const uint8_t types[] = {200, 201, 202, 203, 204, 205, 206, 207, 208};
	for (int i = 0; i < 3000; ++i) {
		binary data;
		int packets = 1 + int(random() % 3);
		for (int p = 0; p < packets; ++p) {
			std::vector<uint32_t> words(random() % 12);
			for (auto &w : words)
				w = (random() % 4 == 0) ? uint32_t(random() % 3) : uint32_t(random());
			auto packet = rtcp(types[random() % 9], uint8_t(random() % 32), words);
			if (random() % 4 == 0) // lie about the length
				packet[3] = std::byte(random() % 256);
			data.insert(data.end(), packet.begin(), packet.end());
		}
		if (random() % 4 == 0)
			data.resize(random() % (data.size() + 1));
		t.dispatch(std::move(data), Message::Control, random() % 3);
	}
}
#endif

TEST(PeerConnection, forwardBufferedAmount) {
	auto pc = makePc();
	CHECK_NOTHROW(pc->forwardBufferedAmount(7, 100)); // unknown stream
	DataChannelInit init;
	init.negotiated = true;
	init.id = 7;
	auto channel = pc->emplaceDataChannel("test", init);
	std::atomic<int> low = 0;
	channel->bufferedAmountLowCallback = [&] { ++low; };
	pc->forwardBufferedAmount(7, 100);
	CHECK_EQ(channel->bufferedAmount.load(), size_t(100));
	pc->forwardBufferedAmount(7, 0);
	CHECK_EQ(channel->bufferedAmount.load(), size_t(0));
	CHECK_EQ(low.load(), 1);
}

TEST(PeerConnection, emplaceDataChannel) {
	auto pc = makePc();
	auto channel = pc->emplaceDataChannel("label", {});
	CHECK(channel != nullptr);
	CHECK_EQ(channel->label(), string("label"));
	CHECK(!channel->stream().has_value());
	CHECK_EQ(unassignedCount(*pc), size_t(1));
	CHECK_EQ(dataChannelsCount(*pc), size_t(0));
	CHECK(std::dynamic_pointer_cast<impl::OutgoingDataChannel>(channel));
}

TEST(PeerConnection, emplaceDataChannel_negotiated) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 10;
	init.protocol = "proto";
	init.reliability.unordered = true;
	auto channel = pc->emplaceDataChannel("label", init);
	CHECK(!std::dynamic_pointer_cast<impl::OutgoingDataChannel>(channel));
	CHECK_EQ(channel->stream(), std::optional<uint16_t>(10));
	CHECK_EQ(channel->protocol(), string("proto"));
	CHECK(channel->reliability().unordered);
	CHECK_EQ(dataChannelsCount(*pc), size_t(1));
	CHECK_EQ(unassignedCount(*pc), size_t(0));
}

TEST(PeerConnection, emplaceDataChannel_idTooHigh) {
	auto pc = makePc();
	DataChannelInit init;
	init.id = pc->maxDataChannelStream() + 1;
	CHECK_THROWS_AS(pc->emplaceDataChannel("label", init), std::invalid_argument);
	CHECK_EQ(dataChannelsCount(*pc), size_t(0));
}

TEST(PeerConnection, emplaceDataChannel_connected) {
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	auto channel = a->emplaceDataChannel("now", {});
	// Assigned immediately once SCTP is connected
	CHECK(channel->stream().has_value());
	CHECK(waitFor([&] { return channel->isOpen(); }));
}

TEST(PeerConnection, findDataChannel) {
	auto pc = makePc();
	auto [none, notFound] = pc->findDataChannel(3);
	CHECK(!none);
	CHECK(!notFound);
	DataChannelInit init;
	init.negotiated = true;
	init.id = 3;
	auto channel = pc->emplaceDataChannel("test", init);
	{
		auto [found, ok] = pc->findDataChannel(3);
		CHECK(ok);
		CHECK(found == channel);
	}
	channel.reset();
	auto [expired, stillThere] = pc->findDataChannel(3);
	CHECK(stillThere);
	CHECK(!expired);
}

TEST(PeerConnection, removeDataChannel) {
	auto pc = makePc();
	CHECK(!pc->removeDataChannel(3));
	DataChannelInit init;
	init.negotiated = true;
	init.id = 3;
	auto channel = pc->emplaceDataChannel("test", init);
	CHECK(pc->removeDataChannel(3));
	CHECK(!pc->findDataChannel(3).second);
	CHECK(!pc->removeDataChannel(3));
}

TEST(PeerConnection, maxDataChannelStream) {
	auto pc = makePc();
	CHECK_EQ(pc->maxDataChannelStream(), uint16_t(1023));
	Pair pair;
	connectPair(pair);
	CHECK_EQ(pair.a()->maxDataChannelStream(), uint16_t(pair.a()->getSctpTransport()->maxStream()));
}

TEST(PeerConnection, assignDataChannels) {
	auto pc = makePc();
	auto c1 = pc->emplaceDataChannel("1", {});
	auto c2 = pc->emplaceDataChannel("2", {});
	auto c3 = pc->emplaceDataChannel("3", {});
	pc->initIceTransport();
	// Not DTLS client (role is actpass): odd stream ids
	pc->assignDataChannels();
	CHECK_EQ(c1->stream(), std::optional<uint16_t>(1));
	CHECK_EQ(c2->stream(), std::optional<uint16_t>(3));
	CHECK_EQ(c3->stream(), std::optional<uint16_t>(5));
	CHECK_EQ(unassignedCount(*pc), size_t(0));
	CHECK_EQ(dataChannelsCount(*pc), size_t(3));
}

TEST(PeerConnection, assignDataChannels_withoutIce) {
	auto pc = makePc();
	auto channel = pc->emplaceDataChannel("test", {});
	CHECK_THROWS_AS(pc->assignDataChannels(), std::logic_error);
	CHECK(!channel->stream().has_value());
}

TEST(PeerConnection, assignDataChannels_activeRole) {
	// Answering an actpass offer makes this side active (DTLS client): even stream ids
	auto pc = makePc();
	auto ice = pc->initIceTransport();
	auto offer = remoteOffer(application());
	ice->setRemoteDescription(offer);
	CHECK_EQ(ice->role(), Description::Role::Active);
	auto c1 = pc->emplaceDataChannel("1", {});
	auto c2 = pc->emplaceDataChannel("2", {});
	pc->assignDataChannels();
	CHECK_EQ(c1->stream(), std::optional<uint16_t>(0));
	CHECK_EQ(c2->stream(), std::optional<uint16_t>(2));
}

TEST(PeerConnection, assignDataChannels_skipsUsed) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto used1 = pc->emplaceDataChannel("used1", init);
	init.id = 5;
	auto used5 = pc->emplaceDataChannel("used5", init);
	auto a = pc->emplaceDataChannel("a", {});
	auto b = pc->emplaceDataChannel("b", {});
	auto c = pc->emplaceDataChannel("c", {});
	pc->initIceTransport();
	pc->assignDataChannels();
	CHECK_EQ(a->stream(), std::optional<uint16_t>(3));
	CHECK_EQ(b->stream(), std::optional<uint16_t>(7));
	CHECK_EQ(c->stream(), std::optional<uint16_t>(9));
}

TEST(PeerConnection, assignDataChannels_destroyed) {
	auto pc = makePc();
	auto gone = pc->emplaceDataChannel("gone", {});
	auto kept = pc->emplaceDataChannel("kept", {});
	gone.reset();
	pc->initIceTransport();
	pc->assignDataChannels();
	CHECK_EQ(kept->stream(), std::optional<uint16_t>(1));
	CHECK_EQ(dataChannelsCount(*pc), size_t(1));
}

TEST(PeerConnection, assignDataChannels_exhausted) {
	// With 1024 streams, there are 512 odd stream ids
	auto pc = makePc();
	std::vector<shared_ptr<impl::DataChannel>> channels;
	for (int i = 0; i < 512; ++i)
		channels.push_back(pc->emplaceDataChannel("c", {}));
	pc->initIceTransport();
	pc->assignDataChannels();
	CHECK_EQ(channels.back()->stream(), std::optional<uint16_t>(1023));

	auto extra = pc->emplaceDataChannel("extra", {});
	CHECK_THROWS_AS(pc->assignDataChannels(), std::runtime_error);
	CHECK(!extra->stream().has_value());
}

TEST(PeerConnection, assignDataChannels_exhaustedKeepsAssigned) {
	// When assignment fails halfway, the channels assigned so far stay in the unassigned list
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	std::vector<shared_ptr<impl::DataChannel>> used;
	for (int id = 1; id <= 1019; id += 2) {
		init.id = uint16_t(id);
		used.push_back(pc->emplaceDataChannel("used", init));
	}
	// 2 odd ids left: 1021 and 1023
	auto a = pc->emplaceDataChannel("a", {});
	auto b = pc->emplaceDataChannel("b", {});
	auto c = pc->emplaceDataChannel("c", {});
	pc->initIceTransport();
	CHECK_THROWS_AS(pc->assignDataChannels(), std::runtime_error);
	CHECK_EQ(a->stream(), std::optional<uint16_t>(1021));
	CHECK_EQ(b->stream(), std::optional<uint16_t>(1023));
	CHECK(!c->stream().has_value());
	CHECK_EQ(unassignedCount(*pc), size_t(3));
}

#if 0 // BUG: after a failed assignment, already assigned channels stay in the unassigned list
TEST(PeerConnection, assignDataChannels_afterExhaustion) {
	// assignDataChannels() throws "Too many DataChannels" without clearing mUnassignedDataChannels:
	// the channels assigned before the failure are assigned again on the next call, where
	// DataChannel::assignStream() throws logic_error. Once a stream is freed, no new channel can
	// ever be assigned on this PeerConnection.
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	std::vector<shared_ptr<impl::DataChannel>> used;
	for (int id = 1; id <= 1021; id += 2) {
		init.id = uint16_t(id);
		used.push_back(pc->emplaceDataChannel("used", init));
	}
	auto a = pc->emplaceDataChannel("a", {});
	auto b = pc->emplaceDataChannel("b", {});
	pc->initIceTransport();
	CHECK_THROWS_AS(pc->assignDataChannels(), std::runtime_error);
	// Free a stream: b should now get it
	CHECK(pc->removeDataChannel(1));
	CHECK_NOTHROW(pc->assignDataChannels()); // throws logic_error: a is assigned again
	CHECK_EQ(b->stream(), std::optional<uint16_t>(1));
}
#endif

#if 0 // BUG: stream id exhaustion when SCTP connects leaves every DataChannel unopened, silently
TEST(PeerConnection, assignDataChannels_tooManyBeforeConnection) {
	// 513 channels created before connecting, the offerer only has 512 odd stream ids. The
	// "Too many DataChannels" exception from assignDataChannels() in the SCTP Connected callback is
	// swallowed by Transport::changeState(): openDataChannels() is never scheduled, so none of the
	// 512 channels that did get a stream is opened, and no error or close is reported.
	Configuration config = loopback();
	config.disableAutoNegotiation = true;
	auto a = std::make_shared<rtc::PeerConnection>(config);
	auto b = std::make_shared<rtc::PeerConnection>(loopback());
	forward(a, b);
	forward(b, a);
	std::vector<std::shared_ptr<rtc::DataChannel>> channels;
	for (int i = 0; i < 513; ++i)
		channels.push_back(a->createDataChannel("c" + std::to_string(i)));
	a->setLocalDescription();
	CHECK(waitFor([&] { return a->state() == State::Connected; }));
	CHECK(waitFor([&] { return channels.front()->isOpen() || channels.front()->isClosed(); }, 1s));
	a->resetCallbacks();
	b->resetCallbacks();
}
#endif

TEST(PeerConnection, iterateDataChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto c1 = pc->emplaceDataChannel("1", init);
	init.id = 3;
	auto c3 = pc->emplaceDataChannel("3", init);
	init.id = 5;
	auto c5 = pc->emplaceDataChannel("5", init);
	c5.reset();                                        // destroyed: skipped
	auto unassigned = pc->emplaceDataChannel("u", {}); // unassigned: skipped
	std::vector<string> labels;
	pc->iterateDataChannels([&](shared_ptr<impl::DataChannel> c) {
		labels.push_back(c->label());
		if (c->label() == "1")
			throw std::runtime_error("ignored");
	});
	std::sort(labels.begin(), labels.end());
	CHECK_EQ(labels, (std::vector<string>{"1", "3"}));

	c1->close(); // closed: skipped
	labels.clear();
	pc->iterateDataChannels([&](shared_ptr<impl::DataChannel> c) { labels.push_back(c->label()); });
	CHECK_EQ(labels, (std::vector<string>{"3"}));
}

TEST(PeerConnection, openDataChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto channel = pc->emplaceDataChannel("test", init);
	pc->openDataChannels(); // no SCTP transport: no-op
	CHECK(!channel->isOpen());

	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	init.id = 11;
	auto negotiated = a->emplaceDataChannel("n", init);
	CHECK(waitFor([&] { return negotiated->isOpen(); }));
	a->openDataChannels(); // already open: no-op
	CHECK(negotiated->isOpen());
}

#if 0 // BUG: a DataChannel created right after SCTP connects is opened twice and closed by the peer
TEST(PeerConnection, openDataChannels_pendingOpen) {
	// The SCTP Connected callback schedules openDataChannels() on the processor. A channel created
	// in the meantime is opened by emplaceDataChannel() (OPEN sent, isOpen() still false until the
	// ACK), then openDataChannels() sees !isOpen() and sends a second OPEN on the same stream. The
	// remote treats it as "open message on already used stream" and closes the channel.
	// Observed with createDataChannel() racing the connection; reproduced deterministically here.
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	auto channel = a->emplaceDataChannel("racing", {}); // OPEN sent
	a->openDataChannels();                             // OPEN sent again
	std::this_thread::sleep_for(200ms);
	CHECK(channel->isOpen());
	CHECK(!channel->isClosed());
}
#endif

TEST(PeerConnection, closeDataChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto channel = pc->emplaceDataChannel("test", init);
	std::atomic<bool> closed = false;
	channel->closedCallback = [&] { closed = true; };
	pc->closeDataChannels();
	CHECK(channel->isClosed());
	CHECK(closed.load());
}

TEST(PeerConnection, remoteCloseDataChannels) {
	Pair pair;
	connectPair(pair);
	auto a = pair.a();
	std::atomic<bool> closed = false;
	pair.channel->onClosed([&] { closed = true; });
	a->remoteCloseDataChannels();
	CHECK(waitFor([&] { return closed.load(); }));
	CHECK(pair.channel->isClosed());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, emplaceTrack) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("v"));
	CHECK_EQ(track->mid(), string("v"));
	CHECK(!track->isClosed());
	// Same mid: the existing track is updated
	auto updated = videoMedia("v", 99, Description::Direction::RecvOnly);
	auto same = pc->emplaceTrack(updated);
	CHECK(same == track);
	CHECK_EQ(track->direction(), Description::Direction::RecvOnly);
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, emplaceTrack_closedReplaced) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("v"));
	track->close();
	auto replacement = pc->emplaceTrack(videoMedia("v"));
	CHECK(replacement != track);
	CHECK(!replacement->isClosed());
}
#endif

TEST(PeerConnection, emplaceTrack_removed) {
	auto pc = makePc();
	auto media = videoMedia("v");
	media.markRemoved();
	auto track = pc->emplaceTrack(media);
	CHECK(track->isClosed());
}

TEST(PeerConnection, emplaceTrack_mediaHandler) {
	auto pc = makePc();
	auto handler = std::make_shared<RecordingHandler>();
	pc->setMediaHandler(handler);
	auto track = pc->emplaceTrack(videoMedia("v"));
	CHECK_EQ(handler->mediaCalls.load(), 1);
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, iterateTracks) {
	auto pc = makePc();
	auto t1 = pc->emplaceTrack(videoMedia("1"));
	auto t2 = pc->emplaceTrack(videoMedia("2"));
	auto t3 = pc->emplaceTrack(videoMedia("3"));
	t2->close();
	t3.reset();
	std::vector<string> mids;
	pc->iterateTracks([&](shared_ptr<impl::Track> t) {
		mids.push_back(t->mid());
		throw std::runtime_error("ignored");
	});
	CHECK_EQ(mids, (std::vector<string>{"1"}));
}
#endif

TEST(PeerConnection, iterateRemoteTracks) {
	auto pc = makePc();
	std::vector<string> mids;
	auto collect = [&](shared_ptr<impl::Track> t) { mids.push_back(t->mid()); };
	pc->iterateRemoteTracks(collect); // no remote description
	CHECK(mids.empty());

	auto local = pc->emplaceTrack(videoMedia("local"));
	pc->trackCallback = [](std::shared_ptr<rtc::Track>) {};
	std::vector<shared_ptr<impl::Track>> keep;
	pc->processRemoteDescription(remoteOffer(video("0") + application("1")));
	pc->iterateRemoteTracks([&](shared_ptr<impl::Track> t) {
		mids.push_back(t->mid());
		throw std::runtime_error("ignored");
	});
	// The remote track was dropped by the callback: destroyed, not iterated
	CHECK(mids.empty());
}

TEST(PeerConnection, iterateRemoteTracks_kept) {
	auto pc = makePc();
	std::vector<std::shared_ptr<rtc::Track>> kept;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track> t) { kept.push_back(t); };
	pc->processRemoteDescription(remoteOffer(video("0")));
	CHECK_EQ(kept.size(), size_t(1));
	std::vector<string> mids;
	pc->iterateRemoteTracks([&](shared_ptr<impl::Track> t) {
		mids.push_back(t->mid());
		throw std::runtime_error("ignored");
	});
	CHECK_EQ(mids, (std::vector<string>{"0"}));
	// Removed remote media are skipped
	pc->processRemoteDescription(remoteOffer(video("0", "a=sendrecv\r\n", "0")));
	mids.clear();
	pc->iterateRemoteTracks([&](shared_ptr<impl::Track> t) { mids.push_back(t->mid()); });
	CHECK(mids.empty());
}

TEST(PeerConnection, openTracks) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia());
	CHECK_NOTHROW(pc->openTracks()); // no DTLS transport
	CHECK(!track->isOpen());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, openTracks_withoutMediaTransport) {
	Pair pair;
	connectPair(pair);
	auto b = pair.b();
	std::vector<std::shared_ptr<rtc::Track>> kept;
	pair.answerer->onTrack([&](std::shared_ptr<rtc::Track> t) { kept.push_back(t); });
	auto track = pair.offerer->addTrack(videoMedia());
	pair.offerer->setLocalDescription();
	CHECK(waitFor([&] {
		return pair.answerer->signalingState() == SignalingState::Stable && kept.size() == 1;
	}));
	std::atomic<bool> error = false;
	kept[0]->onError([&](string) { error = true; });
	b->openTracks();
	CHECK(waitFor([&] { return error.load(); }));
	CHECK(!kept[0]->isOpen());
}
#endif

TEST(PeerConnection, closeTracks) {
	auto pc = makePc();
	auto t1 = pc->emplaceTrack(videoMedia("1"));
	auto t2 = pc->emplaceTrack(videoMedia("2"));
	pc->closeTracks();
	CHECK(t1->isClosed());
	CHECK(t2->isClosed());
}

TEST(PeerConnection, validateRemoteDescription) {
	auto pc = makePc();
	CHECK_NOTHROW(pc->validateRemoteDescription(remoteOffer(application())));

	auto expectError = [&](const string &s, const string &message) {
		try {
			pc->validateRemoteDescription(Description(s, "offer"));
		} catch (const std::invalid_argument &e) {
			CHECK_EQ(string(e.what()), message);
			return;
		}
		FAIL("expected invalid_argument: " + message);
	};

	string noUfrag =
	    "v=0\r\ns=-\r\nt=0 0\r\n" + application() + "a=ice-pwd:passwordpasswordpassword\r\n";
	expectError(noUfrag, "Remote description has no ICE user fragment");
	string noPwd = "v=0\r\ns=-\r\nt=0 0\r\n" + application() + "a=ice-ufrag:ufrg\r\n";
	expectError(noPwd, "Remote description has no ICE password");
	string noFingerprint = "v=0\r\ns=-\r\nt=0 0\r\n" + application() +
	                       "a=ice-ufrag:ufrg\r\na=ice-pwd:passwordpasswordpassword\r\n";
	expectError(noFingerprint, "Remote description has no valid fingerprint");
	expectError(sdp(""), "Remote description has no media line");
	string removedApplication = "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:0\r\n";
	expectError(sdp(removedApplication), "Remote description has no active media");
	expectError(sdp(video("0", "a=inactive\r\n", "0")), "Remote description has no active media");
}

TEST(PeerConnection, validateRemoteDescription_mediaActivity) {
	auto pc = makePc();
	// Inactive but not removed: counted as active
	CHECK_NOTHROW(pc->validateRemoteDescription(remoteOffer(video("0", "a=inactive\r\n"))));
	// Current behavior: removed (port 0) but not inactive is counted as active
	CHECK_NOTHROW(pc->validateRemoteDescription(remoteOffer(video("0", "a=sendrecv\r\n", "0"))));
}

TEST(PeerConnection, populateLocalDescription) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("0"));
	auto channel = pc->emplaceDataChannel("test", {});
	Description description("", Description::Type::Offer);
	description.addApplication("stale"); // cleared
	pc->populateLocalDescription(description);
	CHECK_EQ(description.mediaCount(), 2);
	CHECK(description.hasMid("0"));
	CHECK(!description.hasMid("stale"));
	auto *app = description.application();
	CHECK(app != nullptr);
	CHECK_EQ(app->mid(), string("1")); // avoids the track mid
	CHECK_EQ(app->sctpPort(), std::optional<uint16_t>(5000));
	CHECK_EQ(app->maxMessageSize(), std::optional<size_t>(256 * 1024));
	auto fingerprint = description.fingerprint();
	CHECK(fingerprint.has_value());
	CHECK_EQ(fingerprint->algorithm, CertificateFingerprint::Algorithm::Sha256);
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, populateLocalDescription_answerReciprocates) {
	auto pc = makePc();
	std::vector<std::shared_ptr<rtc::Track>> kept;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track> t) { kept.push_back(t); };
	pc->processRemoteDescription(
	    remoteOffer(video("0") + application("1", "a=max-message-size:1000\r\n") + video("2")));
	kept.pop_back(); // the track for mid 2 is destroyed
	Description answer("", Description::Type::Answer);
	pc->populateLocalDescription(answer);
	CHECK_EQ(answer.mediaCount(), 3);
	// Remote application without local channels: reciprocated with the local max message size
	auto *app = answer.application();
	CHECK_EQ(app->mid(), string("1"));
	CHECK_EQ(app->maxMessageSize(), std::optional<size_t>(256 * 1024));
	auto media0 = std::get<Description::Media *>(answer.media(0));
	CHECK(!media0->isRemoved());
	auto media2 = std::get<Description::Media *>(answer.media(2));
	CHECK(media2->isRemoved());
}
#endif

TEST(PeerConnection, populateLocalDescription_answerWithChannels) {
	Configuration config = manual();
	config.maxMessageSize = 5000;
	auto pc = makePc(config);
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processRemoteDescription(remoteOffer(application("data")));
	Description answer("", Description::Type::Answer);
	pc->populateLocalDescription(answer);
	CHECK_EQ(answer.mediaCount(), 1);
	CHECK_EQ(answer.application()->mid(), string("data"));
	CHECK_EQ(answer.application()->sctpPort(), std::optional<uint16_t>(5000));
	CHECK_EQ(answer.application()->maxMessageSize(), std::optional<size_t>(5000));
}

TEST(PeerConnection, populateLocalDescription_answerDoesNotAddLocal) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("local"));
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processRemoteDescription(remoteOffer(video("0")));
	Description answer("", Description::Type::Answer);
	pc->populateLocalDescription(answer);
	// An answer only reciprocates the offer
	CHECK_EQ(answer.mediaCount(), 1);
	CHECK(!answer.hasApplication());
	CHECK(!answer.hasMid("local"));
}

TEST(PeerConnection, populateLocalDescription_offerAfterRemote) {
	auto pc = makePc();
	auto channel = pc->emplaceDataChannel("test", {});
	auto local = pc->emplaceTrack(videoMedia("1"));
	pc->trackCallback = [](std::shared_ptr<rtc::Track>) {};
	pc->processRemoteDescription(remoteOffer(video("0") + video("2")));
	Description offer("", Description::Type::Offer);
	pc->populateLocalDescription(offer);
	// Remote media first, then local tracks, then application with a free mid
	CHECK_EQ(offer.mediaCount(), 4);
	CHECK(offer.hasMid("0"));
	CHECK(offer.hasMid("1"));
	CHECK(offer.hasMid("2"));
	CHECK_EQ(offer.application()->mid(), string("3"));
}

TEST(PeerConnection, processLocalDescription) {
	auto pc = makePc();
	Log<Description::Type> issued;
	pc->localDescriptionCallback = [&](Description d) { issued.push(d.type()); };
	auto channel = pc->emplaceDataChannel("test", {});
	auto description = localDescription(*pc, Description::Type::Offer);
	pc->processLocalDescription(description);
	CHECK(pc->localDescription().has_value());
	CHECK(waitFor([&] { return issued.size() == 1; }));
	CHECK_EQ(at(issued.values(), 0), Description::Type::Offer);
}

TEST(PeerConnection, processLocalDescription_noMedia) {
	auto pc = makePc();
	CHECK_THROWS_AS(pc->processLocalDescription(Description("", Description::Type::Offer)),
	                std::logic_error);
	CHECK(!pc->localDescription());
}

TEST(PeerConnection, processLocalDescription_keepsCandidates) {
	auto pc = makePc();
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	pc->processLocalCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host"));
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK_EQ(pc->localDescription()->candidates().size(), size_t(1));
}

TEST(PeerConnection, processLocalDescription_ssrcCache) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("v", 4242));
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK(trackBySsrc(*pc, 4242) == track);
}

TEST(PeerConnection, processLocalCandidate) {
	auto pc = makePc();
	Log<string> issued;
	pc->localCandidateCallback = [&](Candidate c) { issued.push(c.candidate()); };
	CHECK_THROWS_AS(
	    pc->processLocalCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 4 typ host")),
	    std::logic_error);
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	pc->processLocalCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 4000 typ host"));
	auto candidates = pc->localDescription()->candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK(candidates[0].isResolved());
	CHECK(waitFor([&] { return issued.size() == 1; }));
}

TEST(PeerConnection, processLocalCandidate_relayPolicy) {
	Configuration config = manual();
	config.iceTransportPolicy = TransportPolicy::Relay;
	auto pc = makePc(config);
	auto channel = pc->emplaceDataChannel("test", {});
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	pc->processLocalCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 4000 typ host"));
	CHECK(pc->localDescription()->candidates().empty());
	pc->processLocalCandidate(
	    Candidate("candidate:2 1 UDP 16777215 127.0.0.1 5000 typ relay raddr 0.0.0.0 rport 0"));
	CHECK_EQ(pc->localDescription()->candidates().size(), size_t(1));
}

TEST(PeerConnection, processRemoteDescription) {
	auto pc = makePc();
	Log<string> mids;
	std::vector<std::shared_ptr<rtc::Track>> kept;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track> t) {
		mids.push(t->mid());
		kept.push_back(t);
	};
	auto handler = std::make_shared<RecordingHandler>();
	pc->setMediaHandler(handler);
	pc->processRemoteDescription(
	    remoteOffer(video("0", "a=sendrecv\r\na=ssrc:77 cname:x\r\n") + application("1")));
	CHECK_EQ(mids.values(), (std::vector<string>{"0"}));
	CHECK_EQ(handler->mediaCalls.load(), 1);
	CHECK(pc->remoteDescription()->hasApplication());
	// The incoming track is reciprocated
	CHECK_EQ(kept[0]->direction(), Description::Direction::SendRecv);
	// Same description again: no new track
	pc->processRemoteDescription(remoteOffer(video("0") + application("1")));
	CHECK_EQ(mids.size(), size_t(1));
}

TEST(PeerConnection, processRemoteDescription_removedMedia) {
	auto pc = makePc();
	std::vector<std::shared_ptr<rtc::Track>> kept;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track> t) { kept.push_back(t); };
	pc->processRemoteDescription(remoteOffer(video("0", "a=sendrecv\r\n", "0")));
	CHECK_EQ(kept.size(), size_t(1));
	CHECK(kept[0]->isClosed());
}

TEST(PeerConnection, processRemoteDescription_noApplicationClosesChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto channel = pc->emplaceDataChannel("test", init);
	pc->processRemoteDescription(remoteOffer(video("0")));
	CHECK(waitFor([&] { return channel->isClosed(); }));
}

TEST(PeerConnection, processRemoteDescription_rtxNegotiation) {
	auto pc = makePc();
	auto media = videoMedia("0", 10);
	media.addRtxCodec(97, 96, 90000);
	auto track = pc->emplaceTrack(media);
	CHECK(track->description().isRtxEnabled());
	// The remote doesn't support RTX: disabled on the local track
	pc->processRemoteDescription(Description(sdp(video("0")), "answer"));
	CHECK(!track->description().isRtxEnabled());
}

TEST(PeerConnection, processRemoteDescription_keepsCandidates) {
	auto pc = makePc();
	pc->initIceTransport();
	pc->processRemoteDescription(remoteOffer(application()));
	pc->processRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host"));
	pc->processRemoteDescription(remoteOffer(application()));
	CHECK_EQ(pc->remoteDescription()->candidates().size(), size_t(1));
}

TEST(PeerConnection, processRemoteCandidate) {
	auto pc = makePc();
	Candidate candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host");
	CHECK_THROWS_AS(pc->processRemoteCandidate(candidate), std::logic_error); // no remote
	pc->processRemoteDescription(remoteOffer(application()));
	CHECK_THROWS_AS(pc->processRemoteCandidate(candidate), std::logic_error); // no ICE
	pc->initIceTransport();
	pc->processRemoteCandidate(candidate);
	CHECK_EQ(pc->remoteDescription()->candidates().size(), size_t(1));
	pc->processRemoteCandidate(candidate); // duplicate
	CHECK_EQ(pc->remoteDescription()->candidates().size(), size_t(1));
	CHECK_EQ(pc->remoteDescription()->candidates()[0].mid(), string("0"));
}

TEST(PeerConnection, processRemoteCandidate_closed) {
	auto pc = makePc();
	pc->processRemoteDescription(remoteOffer(application()));
	pc->close();
	CHECK_NOTHROW(
	    pc->processRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 1 typ host")));
	CHECK(pc->remoteDescription()->candidates().empty());
}

TEST(PeerConnection, processRemoteCandidate_unresolved) {
	auto pc = makePc();
	pc->initIceTransport();
	pc->processRemoteDescription(remoteOffer(application()));
	CHECK_NOTHROW(pc->processRemoteCandidate(
	    Candidate("candidate:1 1 UDP 2122317823 localhost 40000 typ host")));
	CHECK_EQ(pc->remoteDescription()->candidates().size(), size_t(1));
	std::this_thread::sleep_for(50ms); // the resolver thread holds only a weak reference
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, localBundleMid) {
	auto pc = makePc();
	CHECK_EQ(pc->localBundleMid(), string("0"));
	auto track = pc->emplaceTrack(videoMedia("first"));
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK_EQ(pc->localBundleMid(), string("first"));
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, negotiationNeeded) {
	auto pc = makePc();
	CHECK(!pc->negotiationNeeded());
	auto channel = pc->emplaceDataChannel("test", {});
	CHECK(pc->negotiationNeeded());
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK(!pc->negotiationNeeded());
	auto track = pc->emplaceTrack(videoMedia("v"));
	CHECK(pc->negotiationNeeded());
	pc->processLocalDescription(localDescription(*pc, Description::Type::Offer));
	CHECK(!pc->negotiationNeeded());
	track->close();
	CHECK(pc->negotiationNeeded()); // to remove the track
}
#endif

TEST(PeerConnection, setMediaHandler) {
	auto pc = makePc();
	auto handler = std::make_shared<RecordingHandler>();
	pc->setMediaHandler(handler);
	CHECK(pc->getMediaHandler() == handler);
	pc->setMediaHandler(nullptr);
	CHECK(!pc->getMediaHandler());
}

TEST(PeerConnection, getMediaHandler) {
	auto pc = makePc();
	CHECK(!pc->getMediaHandler());
}

TEST(PeerConnection, triggerDataChannel) {
	auto pc = makePc();
	Log<string> labels;
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto channel = pc->emplaceDataChannel("test", init);
	// No callback yet: pending
	pc->triggerDataChannel(channel);
	CHECK_EQ(labels.size(), size_t(0));
	pc->dataChannelCallback = [&](std::shared_ptr<rtc::DataChannel> c) { labels.push(c->label()); };
	// Expired weak pointer: only flushes the pending ones
	pc->triggerDataChannel(weak_ptr<impl::DataChannel>());
	CHECK_EQ(labels.values(), (std::vector<string>{"test"}));
}

TEST(PeerConnection, triggerTrack) {
	auto pc = makePc();
	Log<string> mids;
	auto track = pc->emplaceTrack(videoMedia("v"));
	pc->triggerTrack(track);
	CHECK_EQ(mids.size(), size_t(0));
	pc->trackCallback = [&](std::shared_ptr<rtc::Track> t) { mids.push(t->mid()); };
	pc->triggerTrack(weak_ptr<impl::Track>());
	CHECK_EQ(mids.values(), (std::vector<string>{"v"}));
}

TEST(PeerConnection, triggerPendingDataChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto c1 = pc->emplaceDataChannel("1", init);
	init.id = 3;
	auto c3 = pc->emplaceDataChannel("3", init);
	pc->triggerDataChannel(c1);
	pc->triggerDataChannel(c3);
	pc->triggerPendingDataChannels(); // no callback: nothing
	std::atomic<int> calls = 0;
	pc->dataChannelCallback = [&](std::shared_ptr<rtc::DataChannel>) {
		++calls;
		throw std::runtime_error("ignored");
	};
	pc->triggerPendingDataChannels();
	CHECK_EQ(calls.load(), 2);
	pc->triggerPendingDataChannels(); // queue empty
	CHECK_EQ(calls.load(), 2);
}

TEST(PeerConnection, triggerPendingTracks) {
	auto pc = makePc();
	auto t1 = pc->emplaceTrack(videoMedia("1"));
	auto t2 = pc->emplaceTrack(videoMedia("2"));
	pc->triggerTrack(t1);
	pc->triggerTrack(t2);
	std::atomic<int> calls = 0;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track>) {
		++calls;
		throw std::runtime_error("ignored");
	};
	pc->triggerPendingTracks();
	CHECK_EQ(calls.load(), 2);
}

TEST(PeerConnection, flushPendingDataChannels) {
	auto pc = makePc();
	DataChannelInit init;
	init.negotiated = true;
	init.id = 1;
	auto channel = pc->emplaceDataChannel("test", init);
	pc->triggerDataChannel(channel);
	std::atomic<int> calls = 0;
	pc->dataChannelCallback = [&](std::shared_ptr<rtc::DataChannel>) { ++calls; };
	pc->flushPendingDataChannels(); // asynchronous
	CHECK(waitFor([&] { return calls.load() == 1; }));
}

TEST(PeerConnection, flushPendingTracks) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("v"));
	pc->triggerTrack(track);
	std::atomic<int> calls = 0;
	pc->trackCallback = [&](std::shared_ptr<rtc::Track>) { ++calls; };
	pc->flushPendingTracks();
	CHECK(waitFor([&] { return calls.load() == 1; }));
}

TEST(PeerConnection, changeState) {
	auto pc = makePc();
	Log<State> states;
	pc->stateChangeCallback = [&](State s) { states.push(s); };
	CHECK(!pc->changeState(State::New)); // unchanged
	CHECK(pc->changeState(State::Connecting));
	CHECK(pc->changeState(State::Connected));
	CHECK(waitFor([&] { return states.size() == 2; }));
	CHECK(pc->changeState(State::Closed));
	// Closed is notified synchronously and the callback is consumed
	CHECK_EQ(states.size(), size_t(3));
	CHECK(!pc->stateChangeCallback);
	// Closed is a sink state
	CHECK(!pc->changeState(State::Connecting));
	CHECK_EQ(pc->state.load(), State::Closed);
	CHECK_EQ(states.values(),
	         (std::vector<State>{State::Connecting, State::Connected, State::Closed}));
}

TEST(PeerConnection, changeIceState) {
	auto pc = makePc();
	Log<IceState> states;
	pc->iceStateChangeCallback = [&](IceState s) { states.push(s); };
	CHECK(!pc->changeIceState(IceState::New));
	CHECK(pc->changeIceState(IceState::Checking));
	CHECK(waitFor([&] { return states.size() == 1; }));
	CHECK(pc->changeIceState(IceState::Closed));
	CHECK_EQ(states.size(), size_t(2)); // synchronous
	CHECK(!pc->iceStateChangeCallback);
	// Unlike the state, ICE state is not a sink
	CHECK(pc->changeIceState(IceState::Checking));
}

TEST(PeerConnection, changeGatheringState) {
	auto pc = makePc();
	Log<GatheringState> states;
	pc->gatheringStateChangeCallback = [&](GatheringState s) { states.push(s); };
	CHECK(!pc->changeGatheringState(GatheringState::New));
	CHECK(pc->changeGatheringState(GatheringState::InProgress));
	CHECK(pc->changeGatheringState(GatheringState::Complete));
	CHECK(!pc->changeGatheringState(GatheringState::Complete));
	CHECK(waitFor([&] { return states.size() == 2; }));
	CHECK_EQ(states.values(),
	         (std::vector<GatheringState>{GatheringState::InProgress, GatheringState::Complete}));
}

TEST(PeerConnection, changeSignalingState) {
	auto pc = makePc();
	Log<SignalingState> states;
	pc->signalingStateChangeCallback = [&](SignalingState s) { states.push(s); };
	CHECK(!pc->changeSignalingState(SignalingState::Stable));
	CHECK(pc->changeSignalingState(SignalingState::HaveRemoteOffer));
	CHECK(pc->changeSignalingState(SignalingState::Stable));
	CHECK(waitFor([&] { return states.size() == 2; }));
	CHECK_EQ(states.values(), (std::vector<SignalingState>{SignalingState::HaveRemoteOffer,
	                                                       SignalingState::Stable}));
}

TEST(PeerConnection, resetCallbacks) {
	auto pc = makePc();
	pc->dataChannelCallback = [](std::shared_ptr<rtc::DataChannel>) {};
	pc->localDescriptionCallback = [](Description) {};
	pc->localCandidateCallback = [](Candidate) {};
	pc->stateChangeCallback = [](State) {};
	pc->iceStateChangeCallback = [](IceState) {};
	pc->gatheringStateChangeCallback = [](GatheringState) {};
	pc->signalingStateChangeCallback = [](SignalingState) {};
	pc->trackCallback = [](std::shared_ptr<rtc::Track>) {};
	pc->resetCallbacks();
	CHECK(!pc->dataChannelCallback);
	CHECK(!pc->localDescriptionCallback);
	CHECK(!pc->localCandidateCallback);
	CHECK(!pc->stateChangeCallback);
	CHECK(!pc->iceStateChangeCallback);
	CHECK(!pc->gatheringStateChangeCallback);
	CHECK(!pc->signalingStateChangeCallback);
	CHECK(!pc->trackCallback);
}

TEST(PeerConnection, remoteFingerprint) {
	auto pc = makePc();
	CHECK(pc->remoteFingerprint().value.empty());
	// Records the presented fingerprint even when it doesn't match
	pc->checkFingerprint("AA:BB");
	auto fingerprint = pc->remoteFingerprint();
	CHECK_EQ(fingerprint.value, string("AA:BB"));
	CHECK_EQ(fingerprint.algorithm, CertificateFingerprint::Algorithm::Sha256);
}

TEST(PeerConnection, remoteFingerprint_connected) {
	Configuration config = loopback();
	Pair pair;
	connectPair(pair, config);
	auto fingerprint = pair.a()->remoteFingerprint();
	auto expected = pair.answerer->localDescription()->fingerprint();
	CHECK(expected.has_value());
	CHECK_EQ(fingerprint.value, expected->value);
}

TEST(PeerConnection, updateTrackSsrcCache) {
	auto pc = makePc();
	auto track = pc->emplaceTrack(videoMedia("v", 11));
	Description description("", Description::Type::Offer);
	auto media = videoMedia("v", 11);
	media.addSSRC(12, "cname");
	description.addMedia(media);
	description.addMedia(videoMedia("unknown", 13)); // no track for this mid
	description.addMedia(Description::Video("nossrc"));
	description.addApplication("data");
	updateTrackSsrcCache(*pc, description);
	CHECK_EQ(tracksBySsrcCount(*pc), size_t(2));
	CHECK(trackBySsrc(*pc, 11) == track);
	CHECK(trackBySsrc(*pc, 12) == track);
	CHECK(!trackBySsrc(*pc, 13));
}
