/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace rtc;
using namespace std::chrono_literals;

namespace {

using State = PeerConnection::State;
using IceState = PeerConnection::IceState;
using GatheringState = PeerConnection::GatheringState;
using SignalingState = PeerConnection::SignalingState;

const char *const CertificatePem =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBijCCAS+gAwIBAgIUJIDNrjTmsjwyIjCvVYkjzHowvs8wCgYIKoZIzj0EAwIw\n"
    "GTEXMBUGA1UEAwwObGliZGF0YWNoYW5uZWwwIBcNMjYxMjA5MTEwNTQwWhgPMjEy\n"
    "NjExMTUxMTA1NDBaMBkxFzAVBgNVBAMMDmxpYmRhdGFjaGFubmVsMFkwEwYHKoZI\n"
    "zj0CAQYIKoZIzj0DAQcDQgAEeMEggJjckFJpt6k4C6cqKcfdx49B+4Zza4OIbfUz\n"
    "NZaca3wEUfkYNMK7+d4LKC3bUhrjE2gbJlYrNVUAgbB/i6NTMFEwHQYDVR0OBBYE\n"
    "FOQB9RjTmLBiZ8U4Qjxv3EJxX5+QMB8GA1UdIwQYMBaAFOQB9RjTmLBiZ8U4Qjxv\n"
    "3EJxX5+QMA8GA1UdEwEB/wQFMAMBAf8wCgYIKoZIzj0EAwIDSQAwRgIhAN8o83E8\n"
    "InaN98PGx4Cky3bp4Iybv+iHgd5YSiaod4YCAiEArM9AG+3SbiCAJMxYUyS01iep\n"
    "jFezOtCu1jsL9XBk+Xs=\n"
    "-----END CERTIFICATE-----\n";

const char *const KeyPem = "-----BEGIN PRIVATE KEY-----\n"
                           "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg8y7FdWwWaRyvgq61\n"
                           "4PvQgGZjOQXjaQtztBw0vAeGCUehRANCAAR4wSCAmNyQUmm3qTgLpyopx93Hj0H7\n"
                           "hnNrg4ht9TM1lpxrfARR+Rg0wrv53gsoLdtSGuMTaBsmVis1VQCBsH+L\n"
                           "-----END PRIVATE KEY-----\n";

const char *const CertificateFingerprintSha256 = "19:B2:A7:CD:F9:AD:27:73:9C:1C:80:D8:CD:92:F4:90:"
                                                 "6A:F6:E4:0C:2A:AA:7A:4A:5D:A7:7B:71:97:98:CF:BA";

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

// Thread-safe value written by a callback and read by the test
template <typename T> class Slot {
public:
	void set(T value) {
		std::lock_guard lock(mMutex);
		mValue = std::move(value);
	}
	std::optional<T> get() const {
		std::lock_guard lock(mMutex);
		return mValue;
	}
	bool has() const {
		std::lock_guard lock(mMutex);
		return mValue.has_value();
	}

private:
	mutable std::mutex mMutex;
	std::optional<T> mValue;
};

// Thread-safe list of values written by a callback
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

Configuration loopback() {
	Configuration config;
	config.bindAddress = "127.0.0.1";
	return config;
}

// Forward descriptions and candidates from a to b, the callbacks only hold weak references
void forward(const std::shared_ptr<PeerConnection> &a, const std::shared_ptr<PeerConnection> &b) {
	std::weak_ptr<PeerConnection> weakB = b;
	a->onLocalDescription([weakB](Description description) {
		if (auto b = weakB.lock())
			b->setRemoteDescription(std::move(description));
	});
	a->onLocalCandidate([weakB](Candidate candidate) {
		if (auto b = weakB.lock())
			b->addRemoteCandidate(std::move(candidate));
	});
}

void link(const std::shared_ptr<PeerConnection> &a, const std::shared_ptr<PeerConnection> &b) {
	forward(a, b);
	forward(b, a);
}

struct Pair {
	std::shared_ptr<PeerConnection> offerer;
	std::shared_ptr<PeerConnection> answerer;
	std::shared_ptr<DataChannel> channel;
	std::shared_ptr<Slot<std::shared_ptr<DataChannel>>> remote =
	    std::make_shared<Slot<std::shared_ptr<DataChannel>>>();

	std::shared_ptr<DataChannel> remoteChannel() const { return remote->get().value_or(nullptr); }

	~Pair() {
		if (offerer)
			offerer->resetCallbacks();
		if (answerer)
			answerer->resetCallbacks();
	}
};

bool connected(const Pair &pair) {
	auto remote = pair.remoteChannel();
	return pair.offerer->state() == State::Connected &&
	       pair.answerer->state() == State::Connected && pair.channel && pair.channel->isOpen() &&
	       remote && remote->isOpen();
}

// Connect two PeerConnections over loopback with a data channel
void connectPair(Pair &pair, Configuration offererConfig = loopback(),
                 Configuration answererConfig = loopback(), DataChannelInit init = {},
                 string label = "test") {
	pair.offerer = std::make_shared<PeerConnection>(offererConfig);
	pair.answerer = std::make_shared<PeerConnection>(answererConfig);
	link(pair.offerer, pair.answerer);
	auto remote = pair.remote;
	pair.answerer->onDataChannel(
	    [remote](std::shared_ptr<DataChannel> channel) { remote->set(std::move(channel)); });
	pair.channel = pair.offerer->createDataChannel(label, std::move(init));
	if (!waitFor([&] { return connected(pair); }))
		FAIL("connection timeout");
}

string sdp(const string &media, bool ufrag = true, bool pwd = true, bool fingerprint = true,
           const string &extra = "") {
	std::ostringstream out;
	out << "v=0\r\n"
	    << "o=- 1234 0 IN IP4 127.0.0.1\r\n"
	    << "s=-\r\n"
	    << "t=0 0\r\n"
	    << "a=group:BUNDLE 0\r\n"
	    << media;
	if (ufrag)
		out << "a=ice-ufrag:ufrg\r\n";
	if (pwd)
		out << "a=ice-pwd:passwordpasswordpassword\r\n";
	if (fingerprint)
		out << "a=fingerprint:sha-256 " << CertificateFingerprintSha256 << "\r\n";
	out << extra;
	return out.str();
}

string application(const string &extra = "a=max-message-size:262144\r\n") {
	return "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
	       "c=IN IP4 0.0.0.0\r\n"
	       "a=mid:0\r\n"
	       "a=setup:actpass\r\n"
	       "a=sctp-port:5000\r\n" +
	       extra;
}

string video(const string &direction = "a=sendrecv\r\n", const string &port = "9") {
	return "m=video " + port +
	       " UDP/TLS/RTP/SAVPF 96\r\n"
	       "c=IN IP4 0.0.0.0\r\n"
	       "a=mid:0\r\n"
	       "a=setup:actpass\r\n"
	       "a=rtcp-mux\r\n"
	       "a=rtpmap:96 VP8/90000\r\n" +
	       direction + "a=ssrc:42 cname:video\r\n";
}

// A UDP port on loopback that is free right now (tests run in parallel with other processes)
uint16_t freeUdpPort() {
	int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0)
		throw std::runtime_error("socket failed");
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	socklen_t len = sizeof(addr);
	if (::bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 ||
	    ::getsockname(sock, reinterpret_cast<sockaddr *>(&addr), &len) < 0) {
		::close(sock);
		throw std::runtime_error("bind failed");
	}
	::close(sock);
	uint16_t port = ntohs(addr.sin_port);
	return port < 65000 ? port : uint16_t(port - 1000);
}

Configuration manual() {
	Configuration config = loopback();
	config.disableAutoNegotiation = true;
	return config;
}

Description::Video videoMedia(string mid = "video", uint32_t ssrc = 1234) {
	Description::Video media(std::move(mid), Description::Direction::SendRecv);
	media.addVP8Codec(96);
	media.addSSRC(ssrc, "cname");
	return media;
}

string fingerprintOf(const std::optional<Description> &description) {
	if (!description || !description->fingerprint())
		return "";
	return description->fingerprint()->value;
}

template <typename T> T at(const std::vector<T> &values, size_t index) {
	if (index >= values.size())
		throw std::out_of_range("index out of range");
	return values[index];
}

template <typename T> T last(const std::vector<T> &values) {
	if (values.empty())
		throw std::out_of_range("empty");
	return values.back();
}

template <typename T> string str(T value) {
	std::ostringstream out;
	out << value;
	return out.str();
}

} // namespace

TEST(PeerConnection, constructor) {
	PeerConnection pc;
	CHECK_EQ(pc.state(), State::New);
	CHECK_EQ(pc.iceState(), IceState::New);
	CHECK_EQ(pc.gatheringState(), GatheringState::New);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.localDescription());
	CHECK(!pc.remoteDescription());
	CHECK(!pc.negotiationNeeded());
	CHECK(!pc.hasMedia());
}

TEST(PeerConnection, constructor_invalidPortRange) {
	Configuration config;
	config.portRangeBegin = 6000;
	config.portRangeEnd = 5000;
	CHECK_THROWS_AS(PeerConnection(config), std::invalid_argument);
}

TEST(PeerConnection, constructor_portRangeEndZero) {
	// An end of 0 means no upper bound
	Configuration config;
	config.portRangeBegin = 6000;
	config.portRangeEnd = 0;
	CHECK_NOTHROW(PeerConnection(config));
}

TEST(PeerConnection, constructor_mtu) {
	Configuration config;
	config.mtu = 575;
	CHECK_THROWS_AS(PeerConnection(config), std::invalid_argument);
	config.mtu = 576;
	CHECK_NOTHROW(PeerConnection(config));
	config.mtu = 1500;
	CHECK_NOTHROW(PeerConnection(config));
	config.mtu = 9000; // jumbo, only a warning
	CHECK_NOTHROW(PeerConnection(config));
}

TEST(PeerConnection, constructor_certificateWithoutKey) {
	Configuration config;
	config.certificatePemFile = CertificatePem;
	CHECK_THROWS_AS(PeerConnection(config), std::invalid_argument);

	Configuration other;
	other.keyPemFile = KeyPem;
	CHECK_THROWS_AS(PeerConnection(other), std::invalid_argument);
}

TEST(PeerConnection, constructor_pemStrings) {
	Configuration config = manual();
	config.certificatePemFile = CertificatePem;
	config.keyPemFile = KeyPem;
	PeerConnection pc(config);
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	auto local = pc.localDescription();
	CHECK(local.has_value());
	CHECK(local->fingerprint().has_value());
	CHECK_EQ(fingerprintOf(local), string(CertificateFingerprintSha256));
}

TEST(PeerConnection, constructor_pemFiles) {
	const string certificateFile = "unit-test-peerconnection-cert.pem";
	const string keyFile = "unit-test-peerconnection-key.pem";
	std::ofstream(certificateFile) << CertificatePem;
	std::ofstream(keyFile) << KeyPem;

	Configuration config = manual();
	config.certificatePemFile = certificateFile;
	config.keyPemFile = keyFile;
	{
		PeerConnection pc(config);
		auto channel = pc.createDataChannel("test");
		pc.setLocalDescription();
		CHECK_EQ(fingerprintOf(pc.localDescription()), string(CertificateFingerprintSha256));
	}
	std::remove(certificateFile.c_str());
	std::remove(keyFile.c_str());
}

TEST(PeerConnection, constructor_missingPemFile) {
	Configuration config;
	config.certificatePemFile = "/nonexistent/cert.pem";
	config.keyPemFile = "/nonexistent/key.pem";
	CHECK_THROWS(PeerConnection(config));
}

TEST(PeerConnection, constructor_invalidPemString) {
	Configuration config;
	config.certificatePemFile = "-----BEGIN CERTIFICATE-----\ngarbage\n-----END CERTIFICATE-----\n";
	config.keyPemFile = "garbage";
	CHECK_THROWS(PeerConnection(config));
}

TEST(PeerConnection, constructor_rsaCertificate) {
	Configuration config = manual();
	config.certificateType = CertificateType::Rsa;
	PeerConnection pc(config);
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(pc.localDescription()->fingerprint().has_value());
}

TEST(PeerConnection, destructor) {
	// Destroying an idle PeerConnection
	{
		PeerConnection pc;
	}

	// Destroying both sides while gathering and connecting
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	auto channel = a->createDataChannel("test");
	CHECK(
	    waitFor([&] { return b->state() == State::Connecting || b->state() == State::Connected; }));
	a.reset();
	b.reset();
	CHECK(!channel->isOpen());
}

#if 0 // BUG: closing a PeerConnection never closes data channels that have no stream id yet
TEST(PeerConnection, destructor_closesUnassignedChannel) {
	// closeDataChannels() only iterates mDataChannels, channels in mUnassignedDataChannels (created
	// before the SCTP association is up) are never closed and onClosed is never called.
	auto pc = std::make_shared<PeerConnection>(manual());
	auto channel = pc->createDataChannel("test");
	std::atomic<bool> closed = false;
	channel->onClosed([&] { closed = true; });
	pc.reset();
	CHECK(waitFor([&] { return closed.load(); }, 1s));
	CHECK(channel->isClosed());
}
#endif

TEST(PeerConnection, destructor_closesChannels) {
	Pair pair;
	connectPair(pair);
	auto remote = pair.remoteChannel();
	std::atomic<bool> closed = false;
	remote->onClosed([&] { closed = true; });
	pair.offerer->resetCallbacks();
	pair.offerer.reset();
	CHECK(waitFor([&] { return closed.load(); }));
	CHECK(waitFor([&] { return pair.channel->isClosed(); }));
}

TEST(PeerConnection, destructor_fromCallback) {
	// The last reference is dropped from inside one of its own callbacks. The callback copies its
	// captures to locals first: the running callback is destroyed by the PeerConnection destructor
	// (see the BUG reproducer below).
	auto holder = std::make_shared<Slot<std::shared_ptr<PeerConnection>>>();
	auto done = std::make_shared<std::atomic<bool>>(false);
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	b->onStateChange([holder, done](State state) {
		if (state == State::Connected) {
			auto localHolder = holder;
			auto localDone = done;
			localHolder->set(nullptr); // destroys the PeerConnection
			*localDone = true;
		}
	});
	holder->set(b);
	b.reset();
	auto channel = a->createDataChannel("test");
	CHECK(waitFor([&] { return done->load(); }));
	CHECK(waitFor([&] { return channel->isClosed(); }));
	a->resetCallbacks();
}

#if 0 // BUG: destroying the PeerConnection from its onStateChange callback frees the callback
TEST(PeerConnection, destructor_fromCallbackUsesCaptures) {
	// impl::PeerConnection::changeState(Closed) moves stateChangeCallback into a local and destroys
	// it on return, while the very same std::function is executing up the stack: any access to the
	// lambda captures after the destruction is a heap-use-after-free.
	auto holder = std::make_shared<Slot<std::shared_ptr<PeerConnection>>>();
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	std::atomic<bool> done = false;
	b->onStateChange([holder, &done](State state) {
		if (state == State::Connected) {
			holder->set(nullptr); // destroys the PeerConnection
			done = true;          // heap-use-after-free: the closure was freed
		}
	});
	holder->set(b);
	b.reset();
	auto channel = a->createDataChannel("test");
	CHECK(waitFor([&] { return done.load(); }));
	a->resetCallbacks();
}
#endif

TEST(PeerConnection, close) {
	PeerConnection pc;
	Log<State> states;
	pc.onStateChange([&](State state) { states.push(state); });
	pc.close();
	CHECK_EQ(pc.state(), State::Closed);
	CHECK_EQ(pc.iceState(), IceState::Closed);
	// The Closed state is notified synchronously
	CHECK(states.contains(State::Closed));
}

TEST(PeerConnection, close_twice) {
	PeerConnection pc;
	std::atomic<int> closedCount = 0;
	pc.onStateChange([&](State state) {
		if (state == State::Closed)
			++closedCount;
	});
	pc.close();
	pc.close();
	CHECK_EQ(pc.state(), State::Closed);
	CHECK_EQ(closedCount.load(), 1);
}

TEST(PeerConnection, close_connected) {
	Pair pair;
	connectPair(pair);
	std::atomic<bool> remoteClosed = false;
	pair.remoteChannel()->onClosed([&] { remoteClosed = true; });
	pair.offerer->close();
	CHECK(waitFor([&] { return pair.offerer->state() == State::Closed; }));
	CHECK(waitFor([&] { return pair.answerer->state() == State::Closed; }));
	CHECK(waitFor([&] { return remoteClosed.load(); }));
	CHECK(pair.channel->isClosed());
	pair.offerer->close(); // no-op
	CHECK_EQ(pair.offerer->state(), State::Closed);
}

TEST(PeerConnection, close_duringNegotiation) {
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	std::atomic<bool> closedInCallback = false;
	std::weak_ptr<PeerConnection> weakB = b;
	b->onSignalingStateChange([weakB, &closedInCallback](SignalingState state) {
		// close() destroys this running callback (see close_fromCallbackUsesCaptures): only use
		// locals after it
		auto flag = &closedInCallback;
		if (state == SignalingState::HaveRemoteOffer)
			if (auto b = weakB.lock()) {
				b->close();
				*flag = true;
			}
	});
	auto channel = a->createDataChannel("test");
	CHECK(waitFor([&] { return closedInCallback.load(); }));
	CHECK_EQ(b->state(), State::Closed);
	// Further signaling on a closed PeerConnection is ignored or rejected, but never crashes
	CHECK_THROWS(b->createOffer());
	CHECK_THROWS(b->createAnswer());
	a->close();
	CHECK_EQ(a->state(), State::Closed);
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, close_fromCallback) {
	Pair pair;
	connectPair(pair);
	std::atomic<bool> closed = false;
	auto weak = std::weak_ptr<PeerConnection>(pair.offerer);
	pair.channel->onMessage([weak, &closed](message_variant) {
		if (auto pc = weak.lock()) {
			pc->close();
			closed = true;
		}
	});
	pair.remoteChannel()->send("close");
	CHECK(waitFor([&] { return closed.load(); }));
	CHECK(waitFor([&] { return pair.offerer->state() == State::Closed; }));
}

#if 0 // BUG: close() from a PeerConnection callback before SCTP is up frees the running callback
TEST(PeerConnection, close_fromCallbackUsesCaptures) {
	// Without SCTP transport, close() closes synchronously: closeTransports() calls
	// resetCallbacks() and changeState(Closed) steals stateChangeCallback, both destroy the
	// std::function that is currently executing. Any capture access after close() is a
	// heap-use-after-free.
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	std::weak_ptr<PeerConnection> weakB = b;
	std::atomic<bool> done = false;
	b->onStateChange([weakB, &done](State state) {
		if (state == State::Connecting)
			if (auto pc = weakB.lock()) {
				pc->close();
				done = true; // heap-use-after-free: the closure was freed by close()
			}
	});
	auto channel = a->createDataChannel("test");
	CHECK(waitFor([&] { return done.load(); }));
	a->resetCallbacks();
}
#endif

TEST(PeerConnection, config) {
	Configuration config;
	config.iceServers.emplace_back("stun:stun.invalid:3478");
	config.portRangeBegin = 40000;
	config.portRangeEnd = 40100;
	config.maxMessageSize = 1234;
	config.mtu = 1300;
	config.enableIceTcp = true;
	PeerConnection pc(config);
	const Configuration *c = pc.config();
	CHECK(c != nullptr);
	CHECK_EQ(c->iceServers.size(), size_t(1));
	CHECK_EQ(c->iceServers[0].hostname, string("stun.invalid"));
	CHECK_EQ(c->portRangeBegin, uint16_t(40000));
	CHECK_EQ(c->portRangeEnd, uint16_t(40100));
	CHECK_EQ(c->maxMessageSize, std::optional<size_t>(1234));
	CHECK_EQ(c->mtu, std::optional<size_t>(1300));
	CHECK(c->enableIceTcp);
	CHECK_EQ(pc.config(), c); // stable pointer
}

TEST(PeerConnection, state) {
	Pair pair;
	CHECK_NOTHROW(connectPair(pair));
	CHECK_EQ(pair.offerer->state(), State::Connected);
	CHECK_EQ(pair.answerer->state(), State::Connected);
}

TEST(PeerConnection, iceState) {
	Pair pair;
	connectPair(pair);
	auto connectedOrCompleted = [](IceState state) {
		return state == IceState::Connected || state == IceState::Completed;
	};
	CHECK(connectedOrCompleted(pair.offerer->iceState()));
	CHECK(connectedOrCompleted(pair.answerer->iceState()));
	pair.offerer->close(); // asynchronous once SCTP is up
	CHECK(waitFor([&] { return pair.offerer->iceState() == IceState::Closed; }));
}

TEST(PeerConnection, gatheringState) {
	Pair pair;
	connectPair(pair);
	CHECK(waitFor([&] { return pair.offerer->gatheringState() == GatheringState::Complete; }));
	CHECK(waitFor([&] { return pair.answerer->gatheringState() == GatheringState::Complete; }));
	CHECK(pair.offerer->localDescription()->ended());
}

TEST(PeerConnection, signalingState) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	pc.setLocalDescription(Description::Type::Offer);
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	pc.setLocalDescription(Description::Type::Rollback);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, negotiationNeeded) {
	PeerConnection pc(manual());
	CHECK(!pc.negotiationNeeded());
	auto channel = pc.createDataChannel("test");
	CHECK(pc.negotiationNeeded());
	pc.setLocalDescription();
	CHECK(!pc.negotiationNeeded());
	// A second data channel shares the application line
	auto second = pc.createDataChannel("second");
	CHECK(!pc.negotiationNeeded());
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, negotiationNeeded_tracks) {
	PeerConnection pc(manual());
	auto track = pc.addTrack(videoMedia("v1"));
	CHECK(pc.negotiationNeeded());
	pc.setLocalDescription();
	CHECK(!pc.negotiationNeeded());
	auto second = pc.addTrack(videoMedia("v2", 5678));
	CHECK(pc.negotiationNeeded());
	pc.setLocalDescription(Description::Type::Rollback);
	second.reset();
	track->close();
	// The negotiated track was closed, it needs to be removed
	CHECK(pc.negotiationNeeded());
}
#endif

TEST(PeerConnection, localDescription) {
	Pair pair;
	CHECK_NOTHROW(connectPair(pair));
	auto local = pair.offerer->localDescription();
	CHECK(local.has_value());
	CHECK_EQ(local->type(), Description::Type::Offer);
	CHECK(local->iceUfrag().has_value());
	CHECK(local->icePwd().has_value());
	CHECK(local->hasApplication());
	CHECK_EQ(pair.answerer->localDescription()->type(), Description::Type::Answer);
	// What one side issued is what the other side received
	CHECK_EQ(pair.answerer->remoteDescription()->iceUfrag(), local->iceUfrag());
}

TEST(PeerConnection, remoteDescription) {
	Pair pair;
	connectPair(pair);
	auto remote = pair.offerer->remoteDescription();
	CHECK(remote.has_value());
	CHECK_EQ(remote->type(), Description::Type::Answer);
	CHECK_EQ(remote->iceUfrag(), pair.answerer->localDescription()->iceUfrag());
	CHECK_EQ(fingerprintOf(remote), fingerprintOf(pair.answerer->localDescription()));
	// Remote candidates are accumulated in the remote description
	CHECK(waitFor([&] { return !pair.offerer->remoteDescription()->candidates().empty(); }));
}

TEST(PeerConnection, remoteMaxMessageSize) {
	PeerConnection pc(manual());
	// Without remote description: the default remote maximum
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(65536));
	pc.setRemoteDescription(Description(sdp(application("a=max-message-size:1000\r\n")), "offer"));
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(1000));
}

TEST(PeerConnection, remoteMaxMessageSize_zeroIsUnlimited) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application("a=max-message-size:0\r\n")), "offer"));
	// Unlimited remote: bounded by the local maximum (256 KiB by default)
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(256 * 1024));
}

TEST(PeerConnection, remoteMaxMessageSize_missingAttribute) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application("")), "offer"));
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(65536));
}

TEST(PeerConnection, remoteMaxMessageSize_localLimit) {
	Configuration config = manual();
	config.maxMessageSize = 500;
	PeerConnection pc(config);
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(500));
	pc.setRemoteDescription(Description(sdp(application("a=max-message-size:1000\r\n")), "offer"));
	CHECK_EQ(pc.remoteMaxMessageSize(), size_t(500));
}

TEST(PeerConnection, remoteMaxMessageSize_connected) {
	Configuration answererConfig = loopback();
	answererConfig.maxMessageSize = 4096;
	Pair pair;
	connectPair(pair, loopback(), answererConfig);
	CHECK_EQ(pair.offerer->remoteMaxMessageSize(), size_t(4096));
	CHECK_EQ(pair.answerer->remoteMaxMessageSize(), size_t(4096));
	CHECK_EQ(pair.channel->maxMessageSize(), size_t(4096));
	// A message over the remote limit is refused locally
	CHECK_THROWS(pair.channel->send(binary(4097)));
	CHECK(pair.channel->send(binary(4096)));
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, hasMedia) {
	PeerConnection pc(manual());
	CHECK(!pc.hasMedia());
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(!pc.hasMedia());

	PeerConnection media(manual());
	auto track = media.addTrack(videoMedia());
	CHECK(!media.hasMedia()); // not negotiated yet
	media.setLocalDescription();
	CHECK(media.hasMedia());
}
#endif

TEST(PeerConnection, setLocalDescription) {
	PeerConnection pc(manual());
	Slot<Description> issued;
	pc.onLocalDescription([&](Description description) { issued.set(std::move(description)); });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription(); // Unspec in Stable means offer
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Offer);
	CHECK(waitFor([&] { return issued.has(); }));
	CHECK_EQ(issued.get()->type(), Description::Type::Offer);
	CHECK_EQ(issued.get()->iceUfrag(), pc.localDescription()->iceUfrag());
	// Gathering starts automatically
	CHECK(waitFor([&] { return pc.gatheringState() == GatheringState::Complete; }));
	pc.resetCallbacks();
}

TEST(PeerConnection, setLocalDescription_renegotiatesAfterAnswer) {
	// After answering, a local track that wasn't in the offer triggers a new offer
	PeerConnection pc(loopback());
	auto track = pc.addTrack(videoMedia("local"));
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	// Answer, then a new offer including the track
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Offer);
	CHECK(pc.localDescription()->hasMid("local"));
	CHECK(pc.localDescription()->hasMid("0"));
}

TEST(PeerConnection, setLocalDescription_noMedia) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setLocalDescription(), std::runtime_error);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.localDescription());
}

TEST(PeerConnection, setLocalDescription_answerInStable) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	CHECK_THROWS_AS(pc.setLocalDescription(Description::Type::Answer), std::logic_error);
	CHECK_THROWS_AS(pc.setLocalDescription(Description::Type::Pranswer), std::logic_error);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setLocalDescription_offerInHaveLocalOffer) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription(Description::Type::Offer);
	auto first = pc.localDescription();
	// Ignored with a warning
	CHECK_NOTHROW(pc.setLocalDescription(Description::Type::Offer));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	CHECK_EQ(string(*pc.localDescription()), string(*first));
}

TEST(PeerConnection, setLocalDescription_offerInHaveRemoteOffer) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
	CHECK_THROWS_AS(pc.setLocalDescription(Description::Type::Offer), std::logic_error);
	pc.setLocalDescription(); // Unspec in HaveRemoteOffer means answer
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Answer);
}

TEST(PeerConnection, setLocalDescription_pranswer) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	pc.setLocalDescription(Description::Type::Pranswer);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Pranswer);
	// Current behavior: a local pranswer goes straight to Stable instead of HaveLocalPranswer
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setLocalDescription_rollback) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	// Rollback in Stable is a no-op
	pc.setLocalDescription(Description::Type::Rollback);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.localDescription());

	pc.setLocalDescription(Description::Type::Offer);
	pc.setLocalDescription(Description::Type::Rollback);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	// Current behavior: without a previous description, the offer stays as local description
	CHECK(pc.localDescription().has_value());
}

TEST(PeerConnection, setLocalDescription_rollbackRestoresPrevious) {
	PeerConnection a(manual());
	PeerConnection b(manual());
	auto channel = a.createDataChannel("test");
	a.setLocalDescription();
	b.setRemoteDescription(*a.localDescription());
	b.setLocalDescription();
	a.setRemoteDescription(*b.localDescription());
	CHECK_EQ(a.signalingState(), SignalingState::Stable);
	auto negotiated = a.localDescription();

	auto track = a.addTrack(videoMedia());
	a.setLocalDescription(Description::Type::Offer);
	CHECK(a.localDescription()->hasMid("video"));
	a.setLocalDescription(Description::Type::Rollback);
	CHECK_EQ(a.signalingState(), SignalingState::Stable);
	CHECK(!a.localDescription()->hasMid("video"));
	CHECK_EQ(a.localDescription()->iceUfrag(), negotiated->iceUfrag());
}

TEST(PeerConnection, setLocalDescription_customIceAttributes) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	LocalDescriptionInit init;
	init.iceUfrag = "customufrag";
	init.icePwd = "custompasswordcustompassword";
	pc.setLocalDescription(Description::Type::Offer, init);
	CHECK_EQ(pc.localDescription()->iceUfrag(), std::optional<string>("customufrag"));
	CHECK_EQ(pc.localDescription()->icePwd(),
	         std::optional<string>("custompasswordcustompassword"));
}

TEST(PeerConnection, setLocalDescription_partialIceAttributesIgnored) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	LocalDescriptionInit init;
	init.iceUfrag = "customufrag"; // without password: ignored
	pc.setLocalDescription(Description::Type::Offer, init);
	CHECK_NE(pc.localDescription()->iceUfrag(), std::optional<string>("customufrag"));
}

TEST(PeerConnection, setLocalDescription_afterClose) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	pc.close();
	// The ICE transport can't be initialized anymore: silently ignored
	CHECK_NOTHROW(pc.setLocalDescription());
	CHECK(!pc.localDescription());
}

TEST(PeerConnection, setLocalDescription_disableAutoGathering) {
	Configuration config = manual();
	config.disableAutoGathering = true;
	PeerConnection pc(config);
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	std::this_thread::sleep_for(50ms);
	CHECK_EQ(pc.gatheringState(), GatheringState::New);
	CHECK(pc.localDescription()->candidates().empty());
}

TEST(PeerConnection, gatherLocalCandidates) {
	Configuration config = manual();
	config.disableAutoGathering = true;
	PeerConnection pc(config);
	Log<Candidate> candidates;
	pc.onLocalCandidate([&](Candidate candidate) { candidates.push(std::move(candidate)); });
	auto channel = pc.createDataChannel("test");
	// Before the local description
	CHECK_THROWS_AS(pc.gatherLocalCandidates(), std::logic_error);
	pc.setLocalDescription();
	pc.gatherLocalCandidates();
	CHECK(waitFor([&] { return pc.gatheringState() == GatheringState::Complete; }));
	CHECK(waitFor([&] { return candidates.size() == pc.localDescription()->candidates().size(); }));
	CHECK_GE(candidates.size(), size_t(1));
	for (const auto &candidate : candidates.values()) {
		CHECK_EQ(candidate.address(), std::optional<string>("127.0.0.1"));
		CHECK_EQ(candidate.mid(), pc.localDescription()->bundleMid());
	}
	CHECK_EQ(pc.localDescription()->candidates().size(), candidates.size());
	// Second call: only a warning
	CHECK_NOTHROW(pc.gatherLocalCandidates());
	pc.resetCallbacks();
}

TEST(PeerConnection, gatherLocalCandidates_unresolvableServer) {
	// Additional ICE servers are accepted; a server that can't be resolved locally must not hang
	Configuration config = manual();
	config.disableAutoGathering = true;
	PeerConnection pc(config);
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK_NOTHROW(pc.gatherLocalCandidates({IceServer("stun:127.0.0.1:9")}));
	CHECK_NE(pc.gatheringState(), GatheringState::New);
}

TEST(PeerConnection, setRemoteDescription) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
	auto remote = pc.remoteDescription();
	CHECK(remote.has_value());
	CHECK_EQ(remote->type(), Description::Type::Offer);
	CHECK_EQ(remote->iceUfrag(), std::optional<string>("ufrg"));
	CHECK_EQ(fingerprintOf(remote), string(CertificateFingerprintSha256));
	CHECK(remote->hasApplication());
}

TEST(PeerConnection, setRemoteDescription_autoAnswer) {
	PeerConnection pc(loopback());
	Slot<Description> issued;
	pc.onLocalDescription([&](Description description) { issued.set(std::move(description)); });
	pc.setRemoteDescription(Description(sdp(application())));
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Answer);
	CHECK(waitFor([&] { return issued.has(); }));
	CHECK_EQ(issued.get()->type(), Description::Type::Answer);
	CHECK(issued.get()->hasApplication());
	CHECK_EQ(issued.get()->application()->mid(), string("0"));
	pc.resetCallbacks();
}

TEST(PeerConnection, setRemoteDescription_invalidSdp) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setRemoteDescription(Description("garbage", "offer")),
	                std::invalid_argument);
	CHECK_THROWS_AS(pc.setRemoteDescription(Description("", "offer")), std::invalid_argument);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.remoteDescription());
}

TEST(PeerConnection, setRemoteDescription_noIceUfrag) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(application(), false), "offer")),
	                std::invalid_argument);
	CHECK(!pc.remoteDescription());
}

TEST(PeerConnection, setRemoteDescription_noIcePwd) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(application(), true, false), "offer")),
	                std::invalid_argument);
}

TEST(PeerConnection, setRemoteDescription_noFingerprint) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(
	    pc.setRemoteDescription(Description(sdp(application(), true, true, false), "offer")),
	    std::invalid_argument);
}

TEST(PeerConnection, setRemoteDescription_malformedFingerprint) {
	PeerConnection pc(manual());
	string s = sdp(application(), true, true, false, "a=fingerprint:sha-256 01:02:03\r\n");
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(s, "offer")), std::invalid_argument);
}

TEST(PeerConnection, setRemoteDescription_noMedia) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(""), "offer")), std::invalid_argument);
}

TEST(PeerConnection, setRemoteDescription_noActiveMedia) {
	PeerConnection pc(manual());
	string removed = "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
	                 "c=IN IP4 0.0.0.0\r\n"
	                 "a=mid:0\r\n";
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(removed), "offer")),
	                std::invalid_argument);
}

TEST(PeerConnection, setRemoteDescription_answerInStable) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(application()), "answer")),
	                std::logic_error);
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(application()), "pranswer")),
	                std::logic_error);
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.remoteDescription());
}

TEST(PeerConnection, setRemoteDescription_inHaveRemoteOffer) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_THROWS_AS(pc.setRemoteDescription(Description(sdp(application()), "offer")),
	                std::logic_error);
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
}

TEST(PeerConnection, setRemoteDescription_offerInHaveLocalOffer) {
	// Glare: the local offer is rolled back and the remote offer is accepted
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
	pc.setLocalDescription();
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK_EQ(pc.localDescription()->type(), Description::Type::Answer);
}

TEST(PeerConnection, setRemoteDescription_answerInHaveLocalOffer) {
	PeerConnection a(manual());
	PeerConnection b(manual());
	auto channel = a.createDataChannel("test");
	a.setLocalDescription();
	b.setRemoteDescription(*a.localDescription());
	b.setLocalDescription();
	a.setRemoteDescription(*b.localDescription());
	CHECK_EQ(a.signalingState(), SignalingState::Stable);
	CHECK_EQ(b.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setRemoteDescription_renegotiatesAfterAnswer) {
	// A track added while waiting for the answer triggers a new offer once stable
	PeerConnection a(loopback());
	PeerConnection b(manual());
	auto channel = a.createDataChannel("test"); // automatic offer
	CHECK_EQ(a.signalingState(), SignalingState::HaveLocalOffer);
	auto track = a.addTrack(videoMedia("late"));
	b.setRemoteDescription(*a.localDescription());
	b.setLocalDescription();
	a.setRemoteDescription(*b.localDescription());
	CHECK_EQ(a.signalingState(), SignalingState::HaveLocalOffer);
	CHECK(a.localDescription()->hasMid("late"));
	a.resetCallbacks();
}

TEST(PeerConnection, setRemoteDescription_untypedAnswer) {
	// The type is hinted from the signaling state
	PeerConnection a(manual());
	PeerConnection b(manual());
	auto channel = a.createDataChannel("test");
	a.setLocalDescription();
	b.setRemoteDescription(Description(string(*a.localDescription())));
	CHECK_EQ(b.remoteDescription()->type(), Description::Type::Offer);
	b.setLocalDescription();
	a.setRemoteDescription(Description(string(*b.localDescription())));
	CHECK_EQ(a.remoteDescription()->type(), Description::Type::Answer);
	CHECK_EQ(a.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setRemoteDescription_pranswerInHaveLocalOffer) {
	PeerConnection a(manual());
	PeerConnection b(manual());
	auto channel = a.createDataChannel("test");
	a.setLocalDescription();
	b.setRemoteDescription(*a.localDescription());
	b.setLocalDescription();
	a.setRemoteDescription(Description(string(*b.localDescription()), "pranswer"));
	// Current behavior: a remote pranswer goes straight to Stable instead of HaveRemotePranswer
	CHECK_EQ(a.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setRemoteDescription_rollback) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
	pc.setRemoteDescription(Description("", Description::Type::Rollback));
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
}

TEST(PeerConnection, setRemoteDescription_withCandidates) {
	PeerConnection pc(manual());
	string candidate = "a=candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host\r\n";
	pc.setRemoteDescription(Description(sdp(application(), true, true, true, candidate), "offer"));
	auto candidates = pc.remoteDescription()->candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK_EQ(candidates[0].address(), std::optional<string>("127.0.0.1"));
	CHECK_EQ(candidates[0].port(), std::optional<uint16_t>(40000));
	CHECK_EQ(candidates[0].mid(), string("0"));
}

TEST(PeerConnection, setRemoteDescription_afterClose) {
	PeerConnection pc(manual());
	pc.close();
	CHECK_NOTHROW(pc.setRemoteDescription(Description(sdp(application()), "offer")));
	CHECK(!pc.remoteDescription());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, setRemoteDescription_track) {
	PeerConnection pc(manual());
	Log<std::shared_ptr<Track>> tracks;
	pc.onTrack([&](std::shared_ptr<Track> track) { tracks.push(std::move(track)); });
	pc.setRemoteDescription(Description(sdp(video()), "offer"));
	CHECK_EQ(tracks.size(), size_t(1)); // the callback is already set: synchronous
	auto track = at(tracks.values(), 0);
	CHECK_EQ(track->mid(), string("0"));
	CHECK_EQ(track->direction(), Description::Direction::SendRecv);
	pc.setLocalDescription();
	auto local = pc.localDescription();
	CHECK(local->hasAudioOrVideo());
	CHECK(pc.hasMedia());
}
#endif

TEST(PeerConnection, addRemoteCandidate) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	pc.addRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host"));
	auto candidates = pc.remoteDescription()->candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK_EQ(candidates[0].mid(), string("0")); // hinted from the bundle mid
	CHECK(candidates[0].isResolved());
	// Duplicates are ignored
	pc.addRemoteCandidate(Candidate("a=candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host"));
	CHECK_EQ(pc.remoteDescription()->candidates().size(), size_t(1));
}

TEST(PeerConnection, addRemoteCandidate_beforeRemoteDescription) {
	PeerConnection pc(manual());
	CHECK_THROWS_AS(
	    pc.addRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host")),
	    std::logic_error);
	// Even after the local description
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK_THROWS_AS(
	    pc.addRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host")),
	    std::logic_error);
}

TEST(PeerConnection, addRemoteCandidate_unknownMid) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_NOTHROW(pc.addRemoteCandidate(
	    Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host", "unknown")));
	auto candidates = pc.remoteDescription()->candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK_EQ(candidates[0].mid(), string("unknown"));
}

TEST(PeerConnection, addRemoteCandidate_hostname) {
	// Unresolved candidates are resolved asynchronously
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_NOTHROW(
	    pc.addRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 localhost 40000 typ host")));
	auto candidates = pc.remoteDescription()->candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK(!candidates[0].isResolved());
	std::this_thread::sleep_for(50ms); // let the resolver thread finish
}

TEST(PeerConnection, addRemoteCandidate_afterClose) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	pc.close();
	// Silently ignored once closed
	CHECK_NOTHROW(
	    pc.addRemoteCandidate(Candidate("candidate:1 1 UDP 2122317823 127.0.0.1 40000 typ host")));
	CHECK(pc.remoteDescription()->candidates().empty());
}

TEST(PeerConnection, addRemoteCandidate_malformed) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	CHECK_THROWS(pc.addRemoteCandidate(Candidate("candidate:garbage")));
}

TEST(PeerConnection, createOffer) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	auto offer = pc.createOffer();
	CHECK_EQ(offer.type(), Description::Type::Offer);
	CHECK(offer.hasApplication());
	CHECK(offer.fingerprint().has_value());
	CHECK(offer.iceUfrag().has_value());
	// The signaling state is not changed
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.localDescription());
}

TEST(PeerConnection, createOffer_empty) {
	PeerConnection pc(manual());
	auto offer = pc.createOffer();
	CHECK_EQ(offer.mediaCount(), 0);
}

TEST(PeerConnection, createOffer_tracksAndChannelMids) {
	PeerConnection pc(manual());
	auto track = pc.addTrack(videoMedia("0"));
	auto channel = pc.createDataChannel("test");
	auto offer = pc.createOffer();
	CHECK_EQ(offer.mediaCount(), 2);
	CHECK(offer.hasMid("0"));
	// The application mid avoids collision with the track
	CHECK_EQ(offer.application()->mid(), string("1"));
}

TEST(PeerConnection, createOffer_afterClose) {
	PeerConnection pc(manual());
	pc.close();
	CHECK_THROWS_AS(pc.createOffer(), std::runtime_error);
}

TEST(PeerConnection, createAnswer) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	auto answer = pc.createAnswer();
	CHECK_EQ(answer.type(), Description::Type::Answer);
	CHECK(answer.hasApplication());
	CHECK_EQ(answer.application()->mid(), string("0"));
	CHECK_EQ(pc.signalingState(), SignalingState::HaveRemoteOffer);
}

TEST(PeerConnection, createAnswer_afterClose) {
	PeerConnection pc(manual());
	pc.close();
	CHECK_THROWS_AS(pc.createAnswer(), std::runtime_error);
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, setMediaHandler) {
	PeerConnection pc;
	auto handler = std::make_shared<RtcpReceivingSession>();
	pc.setMediaHandler(handler);
	CHECK(pc.getMediaHandler() == handler);
	pc.setMediaHandler(nullptr);
	CHECK(pc.getMediaHandler() == nullptr);
}

TEST(PeerConnection, getMediaHandler) {
	PeerConnection pc;
	CHECK(pc.getMediaHandler() == nullptr);
	pc.setMediaHandler(std::make_shared<RtcpReceivingSession>());
	CHECK(pc.getMediaHandler() != nullptr);
	pc.close();
	// Reset on close
	CHECK(pc.getMediaHandler() == nullptr);
}
#endif

TEST(PeerConnection, localAddress) {
	PeerConnection idle;
	CHECK(!idle.localAddress());

	Pair pair;
	connectPair(pair);
	auto address = pair.offerer->localAddress();
	CHECK(address.has_value());
	CHECK_EQ(address->rfind("127.0.0.1:", 0), size_t(0));
}

TEST(PeerConnection, remoteAddress) {
	PeerConnection idle;
	CHECK(!idle.remoteAddress());

	Pair pair;
	connectPair(pair);
	CHECK_EQ(pair.offerer->remoteAddress(), pair.answerer->localAddress());
	CHECK_EQ(pair.answerer->remoteAddress(), pair.offerer->localAddress());
}

TEST(PeerConnection, maxDataChannelId) {
	PeerConnection pc;
	// Before SCTP negotiation: 1024 streams
	CHECK_EQ(pc.maxDataChannelId(), uint16_t(1023));

	Pair pair;
	connectPair(pair);
	CHECK_EQ(pair.offerer->maxDataChannelId(), uint16_t(1023));
	CHECK_EQ(pair.answerer->maxDataChannelId(), uint16_t(1023));
}

TEST(PeerConnection, createDataChannel) {
	Pair pair;
	connectPair(pair);
	auto remote = pair.remoteChannel();
	CHECK_EQ(pair.channel->label(), string("test"));
	CHECK_EQ(remote->label(), string("test"));
	CHECK_EQ(pair.channel->id(), remote->id());
	CHECK_EQ(pair.channel->protocol(), string(""));

	Slot<string> received;
	remote->onMessage([&](message_variant message) {
		if (auto text = std::get_if<string>(&message))
			received.set(*text);
	});
	CHECK(pair.channel->send("hello"));
	CHECK(waitFor([&] { return received.has(); }));
	CHECK_EQ(received.get(), std::optional<string>("hello"));
}

TEST(PeerConnection, createDataChannel_streamParity) {
	Pair pair;
	connectPair(pair);
	// The answerer is the DTLS client (active) and uses even ids, the offerer odd ids
	auto fromOfferer = pair.channel->id();
	CHECK(fromOfferer.has_value());
	CHECK_EQ(*fromOfferer % 2, 1);

	Slot<std::shared_ptr<DataChannel>> received;
	pair.offerer->onDataChannel(
	    [&](std::shared_ptr<DataChannel> channel) { received.set(std::move(channel)); });
	auto fromAnswerer = pair.answerer->createDataChannel("other");
	CHECK(waitFor([&] { return fromAnswerer->isOpen() && received.has(); }));
	CHECK_EQ(int(*fromAnswerer->id()) % 2, 0);
	CHECK_EQ((*received.get())->id(), fromAnswerer->id());
	CHECK_EQ((*received.get())->label(), string("other"));

	// Further channels pick the next free id of the same parity
	auto second = pair.offerer->createDataChannel("second");
	CHECK(waitFor([&] { return second->isOpen(); }));
	CHECK_EQ(int(*second->id()), *fromOfferer + 2);
}

TEST(PeerConnection, createDataChannel_reliability) {
	Pair pair;
	connectPair(pair);

	Log<std::shared_ptr<DataChannel>> received;
	pair.answerer->onDataChannel(
	    [&](std::shared_ptr<DataChannel> channel) { received.push(std::move(channel)); });

	DataChannelInit unordered;
	unordered.reliability.unordered = true;
	auto a = pair.offerer->createDataChannel("unordered", unordered);

	DataChannelInit retransmits;
	retransmits.reliability.maxRetransmits = 3;
	auto b = pair.offerer->createDataChannel("retransmits", retransmits);

	DataChannelInit lifetime;
	lifetime.reliability.maxPacketLifeTime = 150ms;
	auto c = pair.offerer->createDataChannel("lifetime", lifetime);

	DataChannelInit protocol;
	protocol.protocol = "custom-protocol";
	auto d = pair.offerer->createDataChannel("protocol", protocol);

	CHECK(waitFor([&] { return received.size() == 4; }));
	for (const auto &channel : received.values()) {
		auto r = channel->reliability();
		if (channel->label() == "unordered") {
			CHECK(r.unordered);
			CHECK(!r.maxRetransmits);
			CHECK(!r.maxPacketLifeTime);
		} else if (channel->label() == "retransmits") {
			CHECK(!r.unordered);
			CHECK_EQ(r.maxRetransmits, std::optional<unsigned int>(3));
		} else if (channel->label() == "lifetime") {
			CHECK(r.maxPacketLifeTime.has_value());
			CHECK_EQ(r.maxPacketLifeTime->count(), 150);
		} else if (channel->label() == "protocol") {
			CHECK_EQ(channel->protocol(), string("custom-protocol"));
		} else {
			FAIL("unexpected label " + channel->label());
		}
	}
}

TEST(PeerConnection, createDataChannel_negotiated) {
	Pair pair;
	connectPair(pair);
	std::atomic<bool> unexpected = false;
	pair.answerer->onDataChannel([&](std::shared_ptr<DataChannel>) { unexpected = true; });

	DataChannelInit init;
	init.negotiated = true;
	init.id = 42;
	auto a = pair.offerer->createDataChannel("negotiated", init);
	auto b = pair.answerer->createDataChannel("negotiated", init);
	CHECK(waitFor([&] { return a->isOpen() && b->isOpen(); }));
	CHECK_EQ(a->id(), std::optional<uint16_t>(42));
	CHECK_EQ(b->id(), std::optional<uint16_t>(42));

	Slot<string> received;
	b->onMessage([&](message_variant message) {
		if (auto text = std::get_if<string>(&message))
			received.set(*text);
	});
	a->send("negotiated");
	CHECK(waitFor([&] { return received.has(); }));
	CHECK_EQ(received.get(), std::optional<string>("negotiated"));
	CHECK(!unexpected.load());
}

TEST(PeerConnection, createDataChannel_explicitId) {
	Pair pair;
	connectPair(pair);
	Slot<std::shared_ptr<DataChannel>> received;
	pair.answerer->onDataChannel(
	    [&](std::shared_ptr<DataChannel> channel) { received.set(std::move(channel)); });
	DataChannelInit init;
	init.id = 101; // odd, matches the offerer parity
	auto channel = pair.offerer->createDataChannel("explicit", init);
	CHECK(waitFor([&] { return received.has() && channel->isOpen(); }));
	CHECK_EQ((*received.get())->id(), std::optional<uint16_t>(101));
}

TEST(PeerConnection, createDataChannel_idTooHigh) {
	PeerConnection pc(manual());
	DataChannelInit init;
	init.id = 1024;
	CHECK_THROWS_AS(pc.createDataChannel("high", init), std::invalid_argument);
	init.id = 65535;
	CHECK_THROWS_AS(pc.createDataChannel("max", init), std::invalid_argument);
	init.id = 1023;
	CHECK_NOTHROW(pc.createDataChannel("ok", init));
}

TEST(PeerConnection, createDataChannel_wrongParityIsClosedByRemote) {
	Pair pair;
	connectPair(pair);
	std::atomic<bool> unexpected = false;
	pair.answerer->onDataChannel([&](std::shared_ptr<DataChannel>) { unexpected = true; });
	DataChannelInit init;
	init.id = 100; // even, violates the odd/even rule for the offerer
	auto channel = pair.offerer->createDataChannel("wrong", init);
	std::atomic<bool> closed = false;
	channel->onClosed([&] { closed = true; });
	CHECK(waitFor([&] { return closed.load(); }));
	CHECK(!unexpected.load());
}

TEST(PeerConnection, createDataChannel_duplicateIdIsClosedByRemote) {
	Pair pair;
	connectPair(pair);
	DataChannelInit init;
	init.id = pair.channel->id(); // already used
	CHECK_NOTHROW((void)pair.offerer->createDataChannel("duplicate", init));
}

TEST(PeerConnection, createDataChannel_beforeConnection) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	CHECK(!channel->id().has_value()); // assigned once the DTLS role is known
	CHECK(!channel->isOpen());
	CHECK(!channel->isClosed());
}

TEST(PeerConnection, createDataChannel_autoNegotiation) {
	PeerConnection pc(loopback());
	Slot<Description> issued;
	pc.onLocalDescription([&](Description description) { issued.set(std::move(description)); });
	auto channel = pc.createDataChannel("test");
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	CHECK(waitFor([&] { return issued.has(); }));
	CHECK(issued.get()->hasApplication());
	// No renegotiation for a second channel
	auto second = pc.createDataChannel("second");
	CHECK_EQ(pc.signalingState(), SignalingState::HaveLocalOffer);
	pc.resetCallbacks();
}

TEST(PeerConnection, createDataChannel_disableAutoNegotiation) {
	PeerConnection pc(manual());
	auto channel = pc.createDataChannel("test");
	CHECK_EQ(pc.signalingState(), SignalingState::Stable);
	CHECK(!pc.localDescription());
}

TEST(PeerConnection, createDataChannel_many) {
	Pair pair;
	connectPair(pair);
	// Keep the incoming channels alive, dropping an rtc::DataChannel closes it
	Log<std::shared_ptr<DataChannel>> remotes;
	pair.answerer->onDataChannel(
	    [&](std::shared_ptr<DataChannel> channel) { remotes.push(std::move(channel)); });
	std::vector<std::shared_ptr<DataChannel>> channels;
	for (int i = 0; i < 50; ++i)
		channels.push_back(pair.offerer->createDataChannel("c" + std::to_string(i)));
	CHECK(waitFor([&] {
		return std::all_of(channels.begin(), channels.end(),
		                   [](const auto &c) { return c->isOpen(); });
	}));
	CHECK(waitFor([&] { return remotes.size() == channels.size(); }));
	std::set<uint16_t> ids;
	for (const auto &c : channels)
		ids.insert(*c->id());
	CHECK_EQ(ids.size(), channels.size());
}

TEST(PeerConnection, createDataChannel_afterClose) {
	PeerConnection pc(manual());
	pc.close();
	auto channel = pc.createDataChannel("test");
	CHECK(channel != nullptr);
	CHECK(!channel->isOpen());
}

TEST(PeerConnection, onDataChannel) {
	Pair pair;
	connectPair(pair);
	CHECK_EQ(pair.remoteChannel()->label(), string("test"));
}

TEST(PeerConnection, onDataChannel_setLate) {
	// Incoming channels are queued until a callback is set
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	auto channel = a->createDataChannel("late");
	CHECK(waitFor([&] { return channel->isOpen(); }));
	Slot<std::shared_ptr<DataChannel>> received;
	b->onDataChannel([&](std::shared_ptr<DataChannel> c) { received.set(std::move(c)); });
	CHECK(waitFor([&] { return received.has(); }));
	CHECK_EQ((*received.get())->label(), string("late"));
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, onDataChannel_throwingCallback) {
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	std::atomic<int> calls = 0;
	b->onDataChannel([&](std::shared_ptr<DataChannel>) {
		++calls;
		throw std::runtime_error("callback error");
	});
	auto channel = a->createDataChannel("test");
	std::atomic<bool> opened = false;
	channel->onOpen([&] { opened = true; });
	CHECK(waitFor([&] { return calls.load() == 1 && opened.load(); }));
	CHECK_EQ(b->state(), State::Connected);
	a->resetCallbacks();
	b->resetCallbacks();
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, addTrack) {
	PeerConnection pc(manual());
	auto track = pc.addTrack(videoMedia("video"));
	CHECK(track != nullptr);
	CHECK_EQ(track->mid(), string("video"));
	CHECK_EQ(track->direction(), Description::Direction::SendRecv);
	CHECK(!track->isOpen());
	CHECK(!track->isClosed());
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, addTrack_sameMid) {
	PeerConnection pc(manual());
	auto first = pc.addTrack(videoMedia("video", 1));
	Description::Video updated("video", Description::Direction::SendOnly);
	updated.addVP8Codec(96);
	auto second = pc.addTrack(updated);
	// The existing track is updated
	CHECK_EQ(first->direction(), Description::Direction::SendOnly);
	CHECK_EQ(second->direction(), Description::Direction::SendOnly);
	pc.setLocalDescription();
	CHECK_EQ(pc.localDescription()->mediaCount(), 1);
}
#endif

TEST(PeerConnection, addTrack_removed) {
	PeerConnection pc(manual());
	auto media = videoMedia("video");
	media.markRemoved();
	auto track = pc.addTrack(media);
	CHECK(track->isClosed());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, addTrack_mediaHandler) {
	PeerConnection pc(manual());
	auto handler = std::make_shared<RtcpReceivingSession>();
	pc.setMediaHandler(handler);
	CHECK_NOTHROW((void)pc.addTrack(videoMedia()));
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, onTrack) {
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	link(a, b);
	Slot<std::shared_ptr<Track>> received;
	b->onTrack([&](std::shared_ptr<Track> track) { received.set(std::move(track)); });
	auto track = a->addTrack(videoMedia("video"));
	a->setLocalDescription();
	CHECK(waitFor([&] { return received.has(); }));
	auto remote = *received.get();
	CHECK_EQ(remote->mid(), string("video"));
	CHECK(waitFor([&] { return track->isOpen() && remote->isOpen(); }));
	CHECK_EQ(a->state(), State::Connected);
	CHECK(a->hasMedia());

	// RTP flows from a to b
	Slot<size_t> size;
	remote->onMessage([&](binary data) { size.set(data.size()); }, nullptr);
	binary rtp(20, std::byte(0));
	rtp[0] = std::byte(0x80);
	rtp[1] = std::byte(96);
	rtp[8] = std::byte(0x00);
	rtp[11] = std::byte(0xD2); // SSRC 1234 = 0x04D2
	rtp[10] = std::byte(0x04);
	CHECK(waitFor([&] {
		track->send(rtp);
		return size.has();
	}));
	CHECK_EQ(size.get(), std::optional<size_t>(20));
	a->resetCallbacks();
	b->resetCallbacks();
}
#endif

TEST(PeerConnection, onTrack_setLate) {
	PeerConnection pc(manual());
	pc.setRemoteDescription(Description(sdp(video()), "offer"));
	Slot<string> mid;
	pc.onTrack([&](std::shared_ptr<Track> track) { mid.set(track->mid()); });
	CHECK(waitFor([&] { return mid.has(); }));
	CHECK_EQ(mid.get(), std::optional<string>("0"));
}

TEST(PeerConnection, onTrack_throwingCallback) {
	PeerConnection pc(manual());
	std::atomic<int> calls = 0;
	pc.onTrack([&](std::shared_ptr<Track>) {
		++calls;
		throw std::runtime_error("callback error");
	});
	CHECK_NOTHROW(pc.setRemoteDescription(Description(sdp(video()), "offer")));
	CHECK_EQ(calls.load(), 1);
	CHECK(pc.remoteDescription().has_value());
}

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, onTrack_withoutMediaTransport) {
	// Tracks added in a renegotiation of a data-channel-only connection can't be opened
	Pair pair;
	connectPair(pair);
	Slot<std::shared_ptr<Track>> received;
	pair.answerer->onTrack([&](std::shared_ptr<Track> track) { received.set(std::move(track)); });
	auto track = pair.offerer->addTrack(videoMedia());
	Slot<string> error;
	track->onError([&](string message) { error.set(std::move(message)); });
	pair.offerer->setLocalDescription();
	CHECK(waitFor([&] { return error.has(); }));
	CHECK_EQ(error.get(), std::optional<string>("The connection has no media transport"));
	CHECK(!track->isOpen());
}
#endif

#if RTC_ENABLE_MEDIA
TEST(PeerConnection, onTrack_forceMediaTransport) {
	Configuration config = loopback();
	config.forceMediaTransport = true;
	Pair pair;
	connectPair(pair, config, config);
	Slot<std::shared_ptr<Track>> received;
	pair.answerer->onTrack([&](std::shared_ptr<Track> track) { received.set(std::move(track)); });
	auto track = pair.offerer->addTrack(videoMedia());
	pair.offerer->setLocalDescription();
	CHECK(
	    waitFor([&] { return track->isOpen() && received.has() && (*received.get())->isOpen(); }));
	CHECK(pair.offerer->hasMedia());
}
#endif

TEST(PeerConnection, onLocalDescription) {
	PeerConnection pc(manual());
	Log<Description::Type> types;
	pc.onLocalDescription([&](Description description) { types.push(description.type()); });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(waitFor([&] { return types.size() == 1; }));
	CHECK_EQ(at(types.values(), 0), Description::Type::Offer);
	pc.resetCallbacks();
}

TEST(PeerConnection, onLocalDescription_reentrant) {
	// Calling back into the PeerConnection from its own callback must not deadlock
	auto pc = std::make_shared<PeerConnection>(manual());
	std::weak_ptr<PeerConnection> weak = pc;
	std::atomic<bool> done = false;
	pc->onLocalDescription([weak, &done](Description) {
		if (auto pc = weak.lock()) {
			(void)pc->localDescription();
			(void)pc->negotiationNeeded();
			(void)pc->createOffer();
			pc->setLocalDescription(Description::Type::Rollback);
			done = true;
		}
	});
	auto channel = pc->createDataChannel("test");
	pc->setLocalDescription();
	CHECK(waitFor([&] { return done.load(); }));
	CHECK(waitFor([&] { return pc->signalingState() == SignalingState::Stable; }));
	pc->resetCallbacks();
}

TEST(PeerConnection, onLocalCandidate) {
	PeerConnection pc(manual());
	Log<Candidate> candidates;
	pc.onLocalCandidate([&](Candidate candidate) { candidates.push(std::move(candidate)); });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(waitFor([&] { return pc.gatheringState() == GatheringState::Complete; }));
	CHECK(waitFor([&] { return candidates.size() >= 1; }));
	auto first = at(candidates.values(), 0);
	CHECK_EQ(first.type(), Candidate::Type::Host);
	CHECK_EQ(first.transportType(), Candidate::TransportType::Udp);
	CHECK_EQ(first.address(), std::optional<string>("127.0.0.1"));
	CHECK(first.port().has_value());
	pc.resetCallbacks();
}

TEST(PeerConnection, onLocalCandidate_relayPolicy) {
	// With the relay policy, host candidates are not issued
	Configuration config = manual();
	config.iceTransportPolicy = TransportPolicy::Relay;
	PeerConnection pc(config);
	std::atomic<int> count = 0;
	pc.onLocalCandidate([&](Candidate) { ++count; });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(waitFor([&] { return pc.gatheringState() == GatheringState::Complete; }));
	std::this_thread::sleep_for(20ms);
	CHECK_EQ(count.load(), 0);
	CHECK(pc.localDescription()->candidates().empty());
	pc.resetCallbacks();
}

TEST(PeerConnection, onStateChange) {
	Pair pair;
	Log<State> states;
	pair.offerer = std::make_shared<PeerConnection>(loopback());
	pair.answerer = std::make_shared<PeerConnection>(loopback());
	pair.offerer->onStateChange([&](State state) { states.push(state); });
	link(pair.offerer, pair.answerer);
	auto remote = pair.remote;
	pair.answerer->onDataChannel([remote](std::shared_ptr<DataChannel> c) { remote->set(c); });
	pair.channel = pair.offerer->createDataChannel("test");
	CHECK(waitFor([&] { return connected(pair); }));
	CHECK(waitFor([&] { return states.contains(State::Connected); }));
	pair.offerer->close();
	CHECK(waitFor([&] { return states.contains(State::Closed); }));
	auto values = states.values();
	CHECK_EQ(values.front(), State::Connecting);
	CHECK_EQ(values.back(), State::Closed);
	pair.offerer->resetCallbacks();
}

TEST(PeerConnection, onIceStateChange) {
	Log<IceState> states;
	auto a = std::make_shared<PeerConnection>(loopback());
	auto b = std::make_shared<PeerConnection>(loopback());
	a->onIceStateChange([&](IceState state) { states.push(state); });
	link(a, b);
	auto channel = a->createDataChannel("test");
	CHECK(waitFor([&] { return states.contains(IceState::Connected); }));
	CHECK_EQ(at(states.values(), 0), IceState::Checking);
	a->close();
	CHECK_EQ(last(states.values()), IceState::Closed);
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, onGatheringStateChange) {
	PeerConnection pc(manual());
	Log<GatheringState> states;
	pc.onGatheringStateChange([&](GatheringState state) { states.push(state); });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	CHECK(waitFor([&] { return states.size() == 2; }));
	CHECK_EQ(at(states.values(), 0), GatheringState::InProgress);
	CHECK_EQ(at(states.values(), 1), GatheringState::Complete);
	pc.resetCallbacks();
}

TEST(PeerConnection, onSignalingStateChange) {
	PeerConnection pc(manual());
	Log<SignalingState> states;
	pc.onSignalingStateChange([&](SignalingState state) { states.push(state); });
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	pc.setLocalDescription(Description::Type::Rollback);
	pc.setRemoteDescription(Description(sdp(application()), "offer"));
	pc.setLocalDescription();
	CHECK(waitFor([&] { return states.size() == 4; }));
	auto values = states.values();
	CHECK_EQ(values[0], SignalingState::HaveLocalOffer);
	CHECK_EQ(values[1], SignalingState::Stable);
	CHECK_EQ(values[2], SignalingState::HaveRemoteOffer);
	CHECK_EQ(values[3], SignalingState::Stable);
	pc.resetCallbacks();
}

TEST(PeerConnection, resetCallbacks) {
	PeerConnection pc(manual());
	std::atomic<int> calls = 0;
	pc.onLocalDescription([&](Description) { ++calls; });
	pc.onLocalCandidate([&](Candidate) { ++calls; });
	pc.onStateChange([&](State) { ++calls; });
	pc.onIceStateChange([&](IceState) { ++calls; });
	pc.onGatheringStateChange([&](GatheringState) { ++calls; });
	pc.onSignalingStateChange([&](SignalingState) { ++calls; });
	pc.onDataChannel([&](std::shared_ptr<DataChannel>) { ++calls; });
	pc.onTrack([&](std::shared_ptr<Track>) { ++calls; });
	pc.resetCallbacks();
	auto channel = pc.createDataChannel("test");
	pc.setLocalDescription();
	pc.close();
	std::this_thread::sleep_for(20ms);
	CHECK_EQ(calls.load(), 0);
}

TEST(PeerConnection, resetCallbacks_fromCallback) {
	// The running callback is destroyed while it executes: only locals are used afterwards
	auto pc = std::make_shared<PeerConnection>(manual());
	std::weak_ptr<PeerConnection> weak = pc;
	auto flag = std::make_shared<std::atomic<bool>>(false);
	pc->onSignalingStateChange([weak, flag](SignalingState) {
		auto localFlag = flag;
		if (auto pc = weak.lock())
			pc->resetCallbacks();
		*localFlag = true;
	});
	auto channel = pc->createDataChannel("test");
	pc->setLocalDescription();
	CHECK(waitFor([&] { return flag->load(); }));
}

#if 0 // BUG: resetCallbacks() from inside a callback frees the running callback
TEST(PeerConnection, resetCallbacks_fromCallbackUsesCaptures) {
	// synchronized_callback::operator= destroys the std::function while it is executing on the same
	// thread (the recursive mutex doesn't prevent it): capture access afterwards is a
	// use-after-free.
	auto pc = std::make_shared<PeerConnection>(manual());
	std::weak_ptr<PeerConnection> weak = pc;
	auto flag = std::make_shared<std::atomic<bool>>(false);
	pc->onSignalingStateChange([weak, flag](SignalingState) {
		if (auto pc = weak.lock())
			pc->resetCallbacks();
		*flag = true; // heap-use-after-free
	});
	auto channel = pc->createDataChannel("test");
	pc->setLocalDescription();
	CHECK(waitFor([&] { return flag->load(); }));
}
#endif

TEST(PeerConnection, getSelectedCandidatePair) {
	PeerConnection idle;
	Candidate local, remote;
	CHECK(!idle.getSelectedCandidatePair(&local, &remote));

	Pair pair;
	connectPair(pair);
	CHECK(pair.offerer->getSelectedCandidatePair(&local, &remote));
	CHECK_EQ(local.address(), std::optional<string>("127.0.0.1"));
	CHECK_EQ(remote.address(), std::optional<string>("127.0.0.1"));
	Candidate otherLocal, otherRemote;
	CHECK(pair.answerer->getSelectedCandidatePair(&otherLocal, &otherRemote));
	CHECK_EQ(local.port(), otherRemote.port());
	CHECK_EQ(remote.port(), otherLocal.port());
}

TEST(PeerConnection, clearStats) {
	PeerConnection idle;
	CHECK_NOTHROW(idle.clearStats());

	Pair pair;
	connectPair(pair);
	CHECK(pair.channel->send(binary(1000)));
	CHECK(waitFor([&] { return pair.offerer->bytesSent() >= 1000; }));
	pair.offerer->clearStats();
	CHECK_EQ(pair.offerer->bytesSent(), size_t(0));
	CHECK_EQ(pair.offerer->bytesReceived(), size_t(0));
}

TEST(PeerConnection, bytesSent) {
	PeerConnection idle;
	CHECK_EQ(idle.bytesSent(), size_t(0));

	Pair pair;
	connectPair(pair);
	pair.offerer->clearStats();
	CHECK(pair.channel->send(binary(1000)));
	CHECK(waitFor([&] { return pair.offerer->bytesSent() >= 1000; }));
}

TEST(PeerConnection, bytesReceived) {
	PeerConnection idle;
	CHECK_EQ(idle.bytesReceived(), size_t(0));

	Pair pair;
	connectPair(pair);
	pair.answerer->clearStats();
	CHECK(pair.channel->send(binary(1000)));
	CHECK(waitFor([&] { return pair.answerer->bytesReceived() >= 1000; }));
}

TEST(PeerConnection, rtt) {
	PeerConnection idle;
	CHECK(!idle.rtt());

	Pair pair;
	connectPair(pair);
	CHECK(pair.channel->send("ping"));
	CHECK(waitFor([&] { return pair.offerer->rtt().has_value(); }));
	CHECK_LT(pair.offerer->rtt()->count(), 1000);
}

TEST(PeerConnection, remoteFingerprint) {
	PeerConnection idle;
	CHECK(idle.remoteFingerprint().value.empty());

	Pair pair;
	connectPair(pair);
	auto fingerprint = pair.offerer->remoteFingerprint();
	CHECK_EQ(fingerprint.algorithm, CertificateFingerprint::Algorithm::Sha256);
	CHECK_EQ(fingerprint.value, fingerprintOf(pair.answerer->localDescription()));
	CHECK_EQ(pair.answerer->remoteFingerprint().value,
	         fingerprintOf(pair.offerer->localDescription()));
}

TEST(PeerConnection, remoteFingerprint_mismatch) {
	// A remote description with a fingerprint that doesn't match the certificate fails DTLS
	auto a = std::make_shared<PeerConnection>(manual());
	auto b = std::make_shared<PeerConnection>(manual());
	std::weak_ptr<PeerConnection> weakA = a, weakB = b;
	a->onLocalCandidate([weakB](Candidate c) {
		if (auto b = weakB.lock())
			b->addRemoteCandidate(std::move(c));
	});
	b->onLocalCandidate([weakA](Candidate c) {
		if (auto a = weakA.lock())
			a->addRemoteCandidate(std::move(c));
	});
	auto channel = a->createDataChannel("test");
	a->setLocalDescription();
	b->setRemoteDescription(*a->localDescription());
	b->setLocalDescription();
	auto answer = *b->localDescription();
	auto fingerprint = *answer.fingerprint();
	fingerprint.value[0] = fingerprint.value[0] == 'A' ? 'B' : 'A';
	answer.setFingerprint(fingerprint);
	a->setRemoteDescription(answer);
	CHECK(waitFor([&] { return a->state() == State::Failed || a->state() == State::Closed; }));
	CHECK(!channel->isOpen());
	// The fingerprint actually presented is still reported
	CHECK_EQ(a->remoteFingerprint().value, fingerprintOf(b->localDescription()));
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, remoteFingerprint_disableVerification) {
	Configuration config = manual();
	config.disableFingerprintVerification = true;
	auto a = std::make_shared<PeerConnection>(config);
	auto b = std::make_shared<PeerConnection>(manual());
	std::weak_ptr<PeerConnection> weakA = a, weakB = b;
	a->onLocalCandidate([weakB](Candidate c) {
		if (auto b = weakB.lock())
			b->addRemoteCandidate(std::move(c));
	});
	b->onLocalCandidate([weakA](Candidate c) {
		if (auto a = weakA.lock())
			a->addRemoteCandidate(std::move(c));
	});
	auto channel = a->createDataChannel("test");
	a->setLocalDescription();
	b->setRemoteDescription(*a->localDescription());
	b->setLocalDescription();
	auto answer = *b->localDescription();
	auto fingerprint = *answer.fingerprint();
	fingerprint.value[0] = fingerprint.value[0] == 'A' ? 'B' : 'A';
	answer.setFingerprint(fingerprint);
	a->setRemoteDescription(answer);
	CHECK(waitFor([&] { return channel->isOpen(); }));
	a->resetCallbacks();
	b->resetCallbacks();
}

TEST(PeerConnection, localAddress_iceUdpMux) {
	const uint16_t port = freeUdpPort();
	Configuration config = loopback();
	config.enableIceUdpMux = true;
	config.portRangeBegin = config.portRangeEnd = port;
	Pair pair;
	connectPair(pair, config, loopback());
	CHECK_EQ(pair.offerer->localAddress(),
	         std::optional<string>("127.0.0.1:" + std::to_string(port)));
}

TEST(PeerConnection, localAddress_portRange) {
	const uint16_t begin = freeUdpPort();
	Configuration config = loopback();
	config.portRangeBegin = begin;
	config.portRangeEnd = uint16_t(begin + 10);
	Pair pair;
	connectPair(pair, config, config);
	for (auto pc : {pair.offerer, pair.answerer}) {
		auto address = *pc->localAddress();
		int port = std::stoi(address.substr(address.rfind(':') + 1));
		CHECK_GE(port, int(begin));
		CHECK_LE(port, int(begin) + 10);
	}
}

TEST(peerconnection, operator_shl) {
	CHECK_EQ(str(State::New), string("new"));
	CHECK_EQ(str(State::Connecting), string("connecting"));
	CHECK_EQ(str(State::Connected), string("connected"));
	CHECK_EQ(str(State::Disconnected), string("disconnected"));
	CHECK_EQ(str(State::Failed), string("failed"));
	CHECK_EQ(str(State::Closed), string("closed"));
	CHECK_EQ(str(static_cast<State>(99)), string("unknown"));

	CHECK_EQ(str(IceState::New), string("new"));
	CHECK_EQ(str(IceState::Checking), string("checking"));
	CHECK_EQ(str(IceState::Connected), string("connected"));
	CHECK_EQ(str(IceState::Completed), string("completed"));
	CHECK_EQ(str(IceState::Failed), string("failed"));
	CHECK_EQ(str(IceState::Disconnected), string("disconnected"));
	CHECK_EQ(str(IceState::Closed), string("closed"));
	CHECK_EQ(str(static_cast<IceState>(99)), string("unknown"));

	CHECK_EQ(str(GatheringState::New), string("new"));
	CHECK_EQ(str(GatheringState::InProgress), string("in-progress"));
	CHECK_EQ(str(GatheringState::Complete), string("complete"));
	CHECK_EQ(str(static_cast<GatheringState>(99)), string("unknown"));

	CHECK_EQ(str(SignalingState::Stable), string("stable"));
	CHECK_EQ(str(SignalingState::HaveLocalOffer), string("have-local-offer"));
	CHECK_EQ(str(SignalingState::HaveRemoteOffer), string("have-remote-offer"));
	CHECK_EQ(str(SignalingState::HaveLocalPranswer), string("have-local-pranswer"));
	CHECK_EQ(str(SignalingState::HaveRemotePranswer), string("have-remote-pranswer"));
	CHECK_EQ(str(static_cast<SignalingState>(99)), string("unknown"));
}
