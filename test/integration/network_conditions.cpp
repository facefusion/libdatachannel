/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Weak and unstable networks, end to end.
//
// Two PeerConnections talk through a UDP relay (NetworkProxy) instead of directly: every ICE check, DTLS record,
// SCTP packet, RTP and RTCP packet crosses it. The relay imposes latency, jitter, random and burst loss,
// duplication, a bandwidth limit with a finite router queue, a path MTU and blackouts, per direction and changeable
// while running, and can rebind its port as a NAT does when a phone switches networks. Candidates are rewritten so
// that each peer sees the relay as the other peer.

#include "media_loopback.hpp"

#if RTC_ENABLE_MEDIA && !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <queue>
#include <regex>

using namespace media_loopback;

namespace {

struct Conditions {
	std::chrono::milliseconds delay{0};
	std::chrono::milliseconds jitter{0}; // extra delay, uniform in [0, jitter]: reorders packets
	double loss = 0;                     // independent loss probability
	double burstEnter = 0;               // Gilbert-Elliott: probability to enter the lossy state per packet
	double burstLeave = 0;               // probability to leave it; every packet is lost while in it
	double duplicate = 0;                // probability to deliver a packet twice
	size_t bandwidth = 0;                // bytes per second, 0 for unlimited
	size_t queue = 32 * 1024;            // router buffer in bytes when bandwidth is limited, tail drop beyond
	size_t mtu = 0;                      // datagrams larger than this are dropped, 0 for no limit
	bool blackout = false;               // drop everything
};

class NetworkProxy {
public:
	enum Side { A = 0, B = 1 }; // A is the first PeerConnection given to connect(), B the second

	NetworkProxy() {
		for (int side : {A, B})
			mSockets[side] = openSocket();
		mThread = std::thread([this]() { run(); });
	}

	~NetworkProxy() {
		mStop = true;
		mThread.join();
		for (int side : {A, B})
			::close(mSockets[side]);
	}

	// Conditions for packets travelling from `from` to the other side
	void set(Side from, Conditions conditions) {
		std::lock_guard lock(mMutex);
		mConditions[from] = conditions;
	}

	void setBoth(Conditions conditions) {
		set(A, conditions);
		set(B, conditions);
	}

	// The relay's address facing `side` changes, as a NAT mapping does: packets `side` still sends to the old port
	// are lost, and from now on it receives from a new port
	void rebind(Side side) {
		std::lock_guard lock(mMutex);
		::close(mSockets[side]);
		mSockets[side] = openSocket();
	}

	// Links both PeerConnections through the relay
	void connect(shared_ptr<PeerConnection> a, shared_ptr<PeerConnection> b) {
		forward(a, b, A);
		forward(b, a, B);
	}

	size_t forwarded() const { return mForwarded; }

private:
	struct Datagram {
		std::chrono::steady_clock::time_point due;
		int to; // side the datagram is delivered to
		binary data;
		bool operator>(const Datagram &other) const { return due > other.due; }
	};

	static int openSocket() {
		int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		::bind(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
		return sock;
	}

	uint16_t port(int side) {
		std::lock_guard lock(mMutex);
		sockaddr_in addr = {};
		socklen_t len = sizeof(addr);
		::getsockname(mSockets[side], reinterpret_cast<sockaddr *>(&addr), &len);
		return ntohs(addr.sin_port);
	}

	// `from`'s candidates reach `to` pointing at the relay socket facing `to`, which then forwards to `from`
	Candidate rewrite(Candidate candidate, Side from) {
		if (auto p = candidate.port()) {
			std::lock_guard lock(mMutex);
			mPeerPorts[from] = *p;
		}
		candidate.changeAddress("127.0.0.1", port(from == A ? B : A));
		return candidate;
	}

	void forward(shared_ptr<PeerConnection> from, shared_ptr<PeerConnection> to, Side side) {
		weak_ptr<PeerConnection> weakTo = to;
		from->onLocalDescription([this, weakTo, side](Description description) {
			string sdp = description;
			std::regex line("a=(candidate:[^\r\n]*)");
			string rewritten;
			auto it = std::sregex_iterator(sdp.begin(), sdp.end(), line);
			size_t last = 0;
			for (; it != std::sregex_iterator(); ++it) {
				rewritten += sdp.substr(last, it->position() - last);
				rewritten += "a=" + rewrite(Candidate(it->str(1)), side).candidate();
				last = it->position() + it->length();
			}
			rewritten += sdp.substr(last);
			if (auto pc = weakTo.lock())
				pc->setRemoteDescription(Description(rewritten, description.type()));
		});
		from->onLocalCandidate([this, weakTo, side](Candidate candidate) {
			if (auto pc = weakTo.lock())
				pc->addRemoteCandidate(rewrite(std::move(candidate), side));
		});
	}

	void run() {
		std::priority_queue<Datagram, std::vector<Datagram>, std::greater<Datagram>> pending;
		std::chrono::steady_clock::time_point linkFree[2] = {};
		bool lossy[2] = {false, false};
		std::mt19937 rng(42);
		std::uniform_real_distribution<double> uniform(0, 1);
		binary buffer(65536);

		while (!mStop) {
			const auto now = std::chrono::steady_clock::now();
			while (!pending.empty() && pending.top().due <= now) {
				const auto &datagram = pending.top();
				std::lock_guard lock(mMutex);
				if (mPeerPorts[datagram.to]) {
					sockaddr_in addr = {};
					addr.sin_family = AF_INET;
					addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
					addr.sin_port = htons(mPeerPorts[datagram.to]);
					// Delivered from the socket facing the receiver, so it sees the relay as its peer
					::sendto(mSockets[datagram.to], datagram.data.data(), datagram.data.size(), 0,
					         reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
					++mForwarded;
				}
				pending.pop();
			}

			pollfd fds[2];
			{
				std::lock_guard lock(mMutex);
				for (int side : {A, B})
					fds[side] = {mSockets[side], POLLIN, 0};
			}
			::poll(fds, 2, 1);

			for (int side : {A, B}) {
				if (!(fds[side].revents & POLLIN))
					continue;
				sockaddr_in source = {};
				socklen_t len = sizeof(source);
				auto size = ::recvfrom(fds[side].fd, buffer.data(), buffer.size(), MSG_DONTWAIT,
				                       reinterpret_cast<sockaddr *>(&source), &len);
				if (size <= 0)
					continue;

				// `side` sends to the relay socket facing it: deliver to the other side
				const int from = side;
				const int to = side == A ? B : A;
				Conditions c;
				{
					std::lock_guard lock(mMutex);
					c = mConditions[from];
				}

				if (c.burstEnter <= 0) {
					lossy[from] = false; // burst loss switched off
				} else if (lossy[from]) {
					if (uniform(rng) < c.burstLeave)
						lossy[from] = false;
				} else if (uniform(rng) < c.burstEnter) {
					lossy[from] = true;
				}
				if (c.blackout || lossy[from] || uniform(rng) < c.loss ||
				    (c.mtu && size_t(size) > c.mtu))
					continue;

				auto due = std::chrono::steady_clock::now();
				if (c.bandwidth) {
					const auto serialization = std::chrono::microseconds(size * 1000000 / c.bandwidth);
					const auto start = std::max(due, linkFree[from]);
					const auto backlog = std::chrono::duration_cast<std::chrono::microseconds>(start - due);
					if (size_t(backlog.count()) * c.bandwidth / 1000000 + size > c.queue)
						continue; // router queue full
					linkFree[from] = start + serialization;
					due = linkFree[from];
				}
				due += c.delay;
				if (c.jitter.count() > 0)
					due += std::chrono::microseconds(
					    std::uniform_int_distribution<long>(0, c.jitter.count() * 1000)(rng));

				binary data(buffer.begin(), buffer.begin() + size);
				if (uniform(rng) < c.duplicate)
					pending.push({due + 1ms, to, data});
				pending.push({due, to, std::move(data)});
			}
		}
	}

	std::mutex mMutex;
	int mSockets[2];
	uint16_t mPeerPorts[2] = {0, 0};
	Conditions mConditions[2];
	std::atomic<bool> mStop = false;
	std::atomic<size_t> mForwarded = 0;
	std::thread mThread;
};

// ---- Connection and data channels ----

struct Link {
	NetworkProxy proxy;
	shared_ptr<PeerConnection> a;
	shared_ptr<PeerConnection> b;
	shared_ptr<DataChannel> channel; // created on a
	std::mutex mutex;
	shared_ptr<DataChannel> remote; // the same channel on b
	std::vector<binary> received;   // messages b received
	std::vector<PeerConnection::State> states;  // a's
	std::vector<PeerConnection::State> statesB; // b's

	explicit Link(Conditions conditions, Configuration config = {}, DataChannelInit init = {}) {
		proxy.setBoth(conditions);
		config.bindAddress = "127.0.0.1";
		a = std::make_shared<PeerConnection>(config);
		b = std::make_shared<PeerConnection>(config);
		proxy.connect(a, b);
		a->onStateChange([this](PeerConnection::State state) {
			std::lock_guard lock(mutex);
			states.push_back(state);
		});
		b->onStateChange([this](PeerConnection::State state) {
			std::lock_guard lock(mutex);
			statesB.push_back(state);
		});
		b->onDataChannel([this](shared_ptr<DataChannel> dc) {
			dc->onMessage([this](message_variant message) {
				std::lock_guard lock(mutex);
				if (auto data = std::get_if<binary>(&message))
					received.push_back(std::move(*data));
			});
			std::lock_guard lock(mutex);
			remote = std::move(dc);
		});
		channel = a->createDataChannel("weak", std::move(init));
	}

	~Link() {
		a->resetCallbacks();
		b->resetCallbacks();
		if (auto r = remoteChannel())
			r->resetCallbacks();
		a->close();
		b->close();
	}

	shared_ptr<DataChannel> remoteChannel() {
		std::lock_guard lock(mutex);
		return remote;
	}

	bool waitOpen(std::chrono::milliseconds timeout = 20s) {
		const bool open = waitFor(
		    [this]() {
			    auto r = remoteChannel();
			    return channel->isOpen() && r && r->isOpen();
		    },
		    timeout);
		if (!open) {
			std::ostringstream out;
			out << "not open: " << history();
			std::lock_guard lock(mutex);
			out << ", local channel " << (channel->isOpen() ? "open" : "closed") << ", remote channel "
			    << (remote ? (remote->isOpen() ? "open" : "closed") : "none") << ", relayed "
			    << proxy.forwarded();
			FAIL(out.str());
		}
		return open;
	}

	size_t receivedCount() {
		std::lock_guard lock(mutex);
		return received.size();
	}

	std::vector<binary> receivedMessages() {
		std::lock_guard lock(mutex);
		return received;
	}

	string history() {
		std::lock_guard lock(mutex);
		std::ostringstream out;
		out << "a:";
		for (auto state : states)
			out << " " << state;
		out << ", b:";
		for (auto state : statesB)
			out << " " << state;
		return out.str();
	}

	bool sawState(PeerConnection::State state) {
		std::lock_guard lock(mutex);
		return std::find(states.begin(), states.end(), state) != states.end();
	}
};

binary message(int index, size_t size) {
	binary data = randomBytes(index + 100000, std::max<size_t>(size, 4));
	for (int i = 0; i < 4; ++i)
		data[i] = byte((index >> (24 - 8 * i)) & 0xFF);
	return data;
}

int messageIndex(const binary &data) {
	int index = 0;
	for (int i = 0; i < 4 && i < int(data.size()); ++i)
		index = (index << 8) | std::to_integer<int>(data[i]);
	return index;
}

// Sends `count` messages of `size` bytes, paced so the SCTP send buffer never fills, and waits for them
void sendMessages(Link &link, int count, size_t size, std::chrono::milliseconds timeout) {
	for (int i = 0; i < count; ++i) {
		link.channel->send(message(i, size));
		waitFor([&]() { return link.channel->bufferedAmount() < 256 * 1024; }, timeout);
	}
	waitFor([&]() { return link.receivedCount() >= size_t(count); }, timeout);
}

// Every message arrived exactly once, intact and in order
void checkReliableOrdered(Link &link, int count, size_t size) {
	auto messages = link.receivedMessages();
	CHECK_EQ(messages.size(), size_t(count));
	for (int i = 0; i < int(messages.size()); ++i) {
		if (messages[i] != message(i, size))
			FAIL("message " + std::to_string(i) + " is wrong or out of order (got message " +
			     std::to_string(messageIndex(messages[i])) + ")");
	}
}

Conditions mobile() { // a decent mobile link: 60 ms one way, 20 ms jitter, 2% loss
	Conditions c;
	c.delay = 60ms;
	c.jitter = 20ms;
	c.loss = 0.02;
	return c;
}

} // namespace

// Connecting

TEST(Network, connect_highLatency) {
	Conditions c;
	c.delay = 300ms; // 600 ms round trip: satellite
	Link link(c);
	CHECK(link.waitOpen(30s));
}

TEST(Network, connect_lossy) {
	Conditions c;
	c.loss = 0.2; // every handshake flight is likely to lose a packet
	Link link(c);
	CHECK(link.waitOpen(30s));
}

TEST(Network, connect_burstLoss) {
	Conditions c;
	c.burstEnter = 0.05;
	c.burstLeave = 0.3;
	Link link(c);
	CHECK(link.waitOpen(30s));
}

TEST(Network, connect_lowBandwidth) {
	Conditions c;
	c.bandwidth = 4000; // 32 kbit/s, an overloaded 2G link
	c.queue = 8 * 1024;
	Link link(c);
	CHECK(link.waitOpen(30s));
}

TEST(Network, connect_duplicated) {
	Conditions c;
	c.duplicate = 0.3;
	Link link(c);
	CHECK(link.waitOpen());
}

TEST(Network, connect_reordered) {
	Conditions c;
	c.jitter = 50ms;
	Link link(c);
	CHECK(link.waitOpen());
}

TEST(Network, connect_smallPathMtu) {
	// A path MTU of 1000 bytes (a tunnel inside a tunnel) with the MTU configured accordingly
	Conditions c;
	c.mtu = 1000;
	Configuration config;
	config.mtu = 1000 - 28; // minus IPv4 and UDP headers
	Link link(c, config);
	CHECK(link.waitOpen());
	sendMessages(link, 5, 64 * 1024, 20s);
	checkReliableOrdered(link, 5, 64 * 1024);
}

TEST(Network, connect_smallPathMtu_unconfigured) {
	// The same path without telling the library: there is no path MTU discovery, but small messages must work
	Conditions c;
	c.mtu = 1000;
	Link link(c);
	CHECK(link.waitOpen());
	sendMessages(link, 20, 100, 10s);
	checkReliableOrdered(link, 20, 100);
}

// Data channels

TEST(Network, dataChannel_reliableOverMobile) {
	Link link(mobile());
	CHECK(link.waitOpen());
	sendMessages(link, 300, 1000, 30s);
	checkReliableOrdered(link, 300, 1000);
}

TEST(Network, dataChannel_reliableOverHeavyLoss) {
	Conditions c;
	c.delay = 50ms;
	c.loss = 0.15;
	Link link(c);
	CHECK(link.waitOpen(30s));
	sendMessages(link, 100, 2000, 60s);
	checkReliableOrdered(link, 100, 2000);
}

TEST(Network, dataChannel_largeMessageOverLoss) {
	Conditions c;
	c.delay = 20ms;
	c.loss = 0.05;
	Link link(c);
	CHECK(link.waitOpen());
	sendMessages(link, 2, 256 * 1024, 60s);
	checkReliableOrdered(link, 2, 256 * 1024);
}

TEST(Network, dataChannel_reliableOverDuplicationAndReordering) {
	Conditions c;
	c.jitter = 30ms;
	c.duplicate = 0.1;
	Link link(c);
	CHECK(link.waitOpen());
	sendMessages(link, 300, 1000, 30s);
	checkReliableOrdered(link, 300, 1000);
}

TEST(Network, dataChannel_reliableOverLowBandwidth) {
	Conditions c;
	c.bandwidth = 64 * 1024; // 512 kbit/s with a small router queue: SCTP must back off, not collapse
	c.queue = 16 * 1024;
	c.delay = 30ms;
	Link link(c);
	CHECK(link.waitOpen());
	sendMessages(link, 200, 4000, 60s); // 800 KB: over 12 s of link time
	checkReliableOrdered(link, 200, 4000);
}

TEST(Network, dataChannel_unreliableOverLoss) {
	// No retransmissions: messages may be lost, but never corrupted, duplicated or reordered
	DataChannelInit init;
	init.reliability.maxRetransmits = 0;
	Link link({}, {}, init);
	CHECK(link.waitOpen());
	Conditions c;
	c.loss = 0.2;
	c.duplicate = 0.1;
	link.proxy.setBoth(c);
	for (int i = 0; i < 300; ++i) {
		link.channel->send(message(i, 500));
		std::this_thread::sleep_for(2ms);
	}
	waitFor([&]() { return link.channel->bufferedAmount() == 0; }, 20s);
	std::this_thread::sleep_for(2s);
	auto messages = link.receivedMessages();
	// 20% packet loss, so roughly 80% should arrive; far fewer means messages are dropped beyond the network loss
	CHECK_GT(messages.size(), size_t(180));
	CHECK_LT(messages.size(), size_t(300));
	int previous = -1;
	for (const auto &m : messages) {
		const int index = messageIndex(m);
		CHECK(m == message(index, 500));
		CHECK_GT(index, previous);
		previous = index;
	}
}

TEST(Network, dataChannel_asymmetricLoss) {
	// Once connected, the path to b stays clean but half of what b sends back (SACKs) is lost
	Link link({});
	CHECK(link.waitOpen());
	Conditions back;
	back.loss = 0.5;
	link.proxy.set(NetworkProxy::B, back);
	sendMessages(link, 200, 1000, 30s);
	checkReliableOrdered(link, 200, 1000);
}

TEST(Network, connect_extremeLoss_reportsOutcome) {
	// Half of b's packets lost from the start: the handshake may well fail, but the application must learn the
	// outcome (open or failed) instead of waiting forever. DTLS gives up after about 31 s of retransmissions.
	Link link({});
	Conditions back;
	back.loss = 0.5;
	link.proxy.set(NetworkProxy::B, back);
	if (!waitFor(
	        [&]() {
		        auto r = link.remoteChannel();
		        return (link.channel->isOpen() && r && r->isOpen()) ||
		               link.sawState(PeerConnection::State::Failed);
	        },
	        45s))
		FAIL("neither open nor failed after 45 s: " + link.history());
}

// Interruptions

TEST(Network, outage_short) {
	// A 3 s tunnel: the connection survives and messages sent during the outage arrive afterwards
	Link link({});
	CHECK(link.waitOpen());
	Conditions dead;
	dead.blackout = true;
	link.proxy.setBoth(dead);
	for (int i = 0; i < 50; ++i)
		link.channel->send(message(i, 1000));
	std::this_thread::sleep_for(3s);
	link.proxy.setBoth({});
	waitFor([&]() { return link.receivedCount() >= 50; }, 20s);
	checkReliableOrdered(link, 50, 1000);
	CHECK(!link.sawState(PeerConnection::State::Failed));
	CHECK(!link.sawState(PeerConnection::State::Closed));
}

TEST(Network, outage_long) {
	// The network never comes back: the application must be told within ICE consent freshness (30 s)
	Link link({});
	CHECK(link.waitOpen());
	Conditions dead;
	dead.blackout = true;
	link.proxy.setBoth(dead);
	CHECK(waitFor(
	    [&]() {
		    return link.sawState(PeerConnection::State::Disconnected) ||
		           link.sawState(PeerConnection::State::Failed);
	    },
	    45s));
}

TEST(Network, natRebinding) {
	// a's address as seen by b changes (Wi-Fi to cellular): the connection either recovers or reports the loss
	Link link({});
	CHECK(link.waitOpen());
	link.proxy.rebind(NetworkProxy::B);
	for (int i = 0; i < 20; ++i)
		link.channel->send(message(i, 1000));
	const bool recovered = waitFor([&]() { return link.receivedCount() >= 20; }, 45s);
	if (!recovered)
		CHECK(link.sawState(PeerConnection::State::Disconnected) ||
		      link.sawState(PeerConnection::State::Failed));
}

TEST(Network, close_duringOutage) {
	// Closing while nothing gets through must return promptly
	Link link({});
	CHECK(link.waitOpen());
	Conditions dead;
	dead.blackout = true;
	link.proxy.setBoth(dead);
	link.channel->send(message(0, 100000));
	const auto start = std::chrono::steady_clock::now();
	link.a->close();
	link.b->close();
	CHECK_LT(std::chrono::steady_clock::now() - start, std::chrono::steady_clock::duration(5s));
}

// Media

namespace {

// Streams through the relay: damaged frames may be dropped, never corrupted or duplicated, and once the network is
// clean again (from frame 40) every frame must arrive
void runMedia(Codec codec, Conditions conditions, std::chrono::milliseconds interval = 20ms) {
	auto proxy = std::make_shared<NetworkProxy>();
	StreamOptions options;
	options.connect = [proxy](shared_ptr<PeerConnection> a, shared_ptr<PeerConnection> b) {
		proxy->connect(a, b);
	};
	options.beforeFrame = [proxy, conditions](int frame) {
		if (frame == 5)
			proxy->setBoth(conditions);
		if (frame == 35)
			proxy->setBoth({});
	};
	options.frameInterval = interval;
	options.wait = 2s;

	auto result = stream(codec, std::make_shared<PassHandler>(), 1000, options);

	std::map<binary, int> sentIndex;
	for (int i = 0; i < int(result.sent.size()); ++i)
		sentIndex.emplace(result.sent[i], i);
	std::map<int, int> deliveries;
	int corrupted = 0;
	string firstCorrupted;
	for (const auto &[timestamp, data] : result.received) {
		auto it = sentIndex.find(data);
		if (it != sentIndex.end()) {
			++deliveries[it->second];
		} else if (++corrupted == 1) {
			const size_t index = timestamp / timestampStep(codec);
			firstCorrupted = describe(codec, timestamp, data,
			                          index < result.sent.size() ? &result.sent[index] : nullptr);
		}
	}
	if (corrupted > 0)
		FAIL(std::to_string(corrupted) + " corrupted frames, first: " + firstCorrupted);

	int duplicated = 0;
	for (const auto &[index, count] : deliveries)
		if (count > 1)
			++duplicated;
	CHECK_EQ(duplicated, 0);

	int missingAfterRecovery = 0;
	for (int i = 40; i < int(result.sent.size()); ++i)
		if (!deliveries.count(i))
			++missingAfterRecovery;
	CHECK_EQ(missingAfterRecovery, 0);
}

Conditions jittery() { // Wi-Fi with interference: packets of one frame overtake each other
	Conditions c;
	c.delay = 20ms;
	c.jitter = 25ms;
	return c;
}

Conditions congested() { // 400 kbit/s uplink with a shallow queue, below the stream's bitrate
	Conditions c;
	c.bandwidth = 50 * 1000;
	c.queue = 12 * 1024;
	return c;
}

Conditions bursty() { // fading radio: losses come in runs
	Conditions c;
	c.burstEnter = 0.03;
	c.burstLeave = 0.25;
	return c;
}

Conditions outage() {
	Conditions c;
	c.blackout = true;
	return c;
}

} // namespace

#define MEDIA_NETWORK_TEST(codec, condition)                                                       \
	TEST(Network, media_##codec##_##condition) { runMedia(Codec::codec, condition()); }

#define MEDIA_NETWORK_TESTS(codec)                                                                 \
	MEDIA_NETWORK_TEST(codec, mobile)                                                              \
	MEDIA_NETWORK_TEST(codec, jittery)                                                             \
	MEDIA_NETWORK_TEST(codec, congested)                                                           \
	MEDIA_NETWORK_TEST(codec, bursty)                                                              \
	MEDIA_NETWORK_TEST(codec, outage)

MEDIA_NETWORK_TESTS(VP8)
MEDIA_NETWORK_TESTS(VP9)
MEDIA_NETWORK_TESTS(Opus)

MEDIA_NETWORK_TEST(AV1, outage)
#if 0 // BUG: AV1RtpDepacketizer joins fragments across lost or reordered packets (BUGS-VIA-INTEGRATION.md #5); jitter alone, without loss, is enough
MEDIA_NETWORK_TEST(AV1, mobile)
MEDIA_NETWORK_TEST(AV1, jittery)
MEDIA_NETWORK_TEST(AV1, congested)
MEDIA_NETWORK_TEST(AV1, bursty)
#endif

MEDIA_NETWORK_TEST(H264, outage)
#if 0 // BUG: H264RtpDepacketizer delivers truncated and empty frames (BUGS-VIA-INTEGRATION.md #6); jitter alone, without loss, is enough
MEDIA_NETWORK_TEST(H264, mobile)
MEDIA_NETWORK_TEST(H264, jittery)
MEDIA_NETWORK_TEST(H264, congested)
MEDIA_NETWORK_TEST(H264, bursty)
#endif

MEDIA_NETWORK_TEST(H265, outage)
#if 0 // BUG: H265RtpDepacketizer delivers truncated and empty frames (BUGS-VIA-INTEGRATION.md #6); jitter alone, without loss, is enough
MEDIA_NETWORK_TEST(H265, mobile)
MEDIA_NETWORK_TEST(H265, jittery)
MEDIA_NETWORK_TEST(H265, congested)
MEDIA_NETWORK_TEST(H265, bursty)
#endif

#endif // RTC_ENABLE_MEDIA && !_WIN32
