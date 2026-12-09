/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include "impl/datachannel.hpp"
#include "impl/internals.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

using namespace rtc;
using namespace std::chrono_literals;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 5000ms) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

shared_ptr<DataChannel> makeStandalone(string label = "label", string protocol = "protocol",
                                       Reliability reliability = {}) {
	return std::make_shared<DataChannel>(std::make_shared<impl::OutgoingDataChannel>(
	    weak_ptr<impl::PeerConnection>(), std::move(label), std::move(protocol),
	    std::move(reliability)));
}

// Two PeerConnections signaling each other directly, on the loopback interface
struct Loopback {
	shared_ptr<PeerConnection> pc1;
	shared_ptr<PeerConnection> pc2;
	std::mutex mutex;
	shared_ptr<DataChannel> remote; // last channel received by pc2

	Loopback() {
		Configuration config;
		config.bindAddress = "127.0.0.1";
		pc1 = std::make_shared<PeerConnection>(config);
		pc2 = std::make_shared<PeerConnection>(config);
		link(pc1, pc2);
		link(pc2, pc1);
		pc2->onDataChannel([this](shared_ptr<DataChannel> dc) {
			std::lock_guard lock(mutex);
			remote = std::move(dc);
		});
	}

	~Loopback() {
		pc1->close();
		pc2->close();
	}

	static void link(shared_ptr<PeerConnection> from, shared_ptr<PeerConnection> to) {
		weak_ptr<PeerConnection> weakTo = to;
		from->onLocalDescription([weakTo](Description description) {
			if (auto pc = weakTo.lock())
				pc->setRemoteDescription(std::move(description));
		});
		from->onLocalCandidate([weakTo](Candidate candidate) {
			if (auto pc = weakTo.lock())
				pc->addRemoteCandidate(std::move(candidate));
		});
	}

	shared_ptr<DataChannel> remoteChannel() {
		std::lock_guard lock(mutex);
		return remote;
	}

	// Create a channel on pc1 and wait until both ends are open
	std::pair<shared_ptr<DataChannel>, shared_ptr<DataChannel>> open(string label,
	                                                                 DataChannelInit init = {}) {
		auto local = pc1->createDataChannel(std::move(label), std::move(init));
		CHECK(waitFor([&]() {
			auto r = remoteChannel();
			return local->isOpen() && r && r->isOpen();
		}));
		return {local, remoteChannel()};
	}
};

} // namespace

TEST(DataChannel, constructor) {
	auto channel = makeStandalone("l", "p");
	CHECK_EQ(channel->label(), string("l"));
	CHECK_EQ(channel->protocol(), string("p"));
	CHECK(!channel->isOpen());
	CHECK(!channel->isClosed());
}

TEST(DataChannel, destructor) {
	auto impl = std::make_shared<impl::OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l",
	                                                        "p", Reliability{});
	{
		DataChannel channel(impl);
		channel.onMessage([](message_variant) {});
	}
	CHECK(!impl->messageCallback); // callbacks reset by the wrapper
	CHECK(!impl->isClosed());      // but the impl is not closed
}

TEST(DataChannel, close) {
	auto channel = makeStandalone();
	int closed = 0;
	channel->onClosed([&]() { ++closed; });
	channel->close();
	CHECK(channel->isClosed());
	CHECK_EQ(closed, 1);
	channel->close();
	CHECK_EQ(closed, 1);
}

TEST(DataChannel, close_propagatesToRemote) {
	Loopback loopback;
	auto localremote = loopback.open("closing");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::atomic<int> remoteClosed = 0;
	remote->onClosed([&]() { ++remoteClosed; });
	local->close();
	CHECK(local->isClosed());
	CHECK(waitFor([&]() { return remoteClosed == 1; }));
	CHECK(remote->isClosed());
	CHECK_THROWS_AS(local->send("x"), std::runtime_error);
}

TEST(DataChannel, stream) {
	CHECK(!makeStandalone()->stream());
	Loopback loopback;
	auto localremote = loopback.open("s");
	auto local = localremote.first;
	auto remote = localremote.second;
	CHECK(local->stream());
	CHECK_EQ(local->stream(), remote->stream());
}

TEST(DataChannel, id) {
	Loopback loopback;
	DataChannelInit init;
	init.id = 43; // pc1 is the DTLS server, it must use odd stream ids
	auto localremote = loopback.open("id", init);
	auto local = localremote.first;
	auto remote = localremote.second;
	CHECK_EQ(local->id(), optional<uint16_t>(43));
	CHECK_EQ(remote->id(), optional<uint16_t>(43));
	CHECK_EQ(local->id(), local->stream());
}

TEST(DataChannel, label) {
	Loopback loopback;
	string label("lab\0el \xe2\x9c\x93", 10);
	auto localremote = loopback.open(label);
	auto local = localremote.first;
	auto remote = localremote.second;
	CHECK_EQ(local->label(), label);
	CHECK_EQ(remote->label(), label);
}

TEST(DataChannel, protocol) {
	Loopback loopback;
	DataChannelInit init;
	init.protocol = "my-protocol";
	auto localremote = loopback.open("p", init);
	auto local = localremote.first;
	auto remote = localremote.second;
	CHECK_EQ(local->protocol(), string("my-protocol"));
	CHECK_EQ(remote->protocol(), string("my-protocol"));
}

TEST(DataChannel, reliability) {
	Loopback loopback;
	DataChannelInit rexmit;
	rexmit.reliability.unordered = true;
	rexmit.reliability.maxRetransmits = 3;
	auto local1remote1 = loopback.open("rexmit", rexmit);
	auto local1 = local1remote1.first;
	auto remote1 = local1remote1.second;
	CHECK(local1->reliability().unordered);
	CHECK(remote1->reliability().unordered);
	CHECK_EQ(remote1->reliability().maxRetransmits, optional<unsigned int>(3));
	CHECK(!remote1->reliability().maxPacketLifeTime);

	DataChannelInit timed;
	timed.reliability.maxPacketLifeTime = 1234ms;
	auto local2remote2 = loopback.open("timed", timed);
	auto local2 = local2remote2.first;
	auto remote2 = local2remote2.second;
	CHECK(!remote2->reliability().unordered);
	CHECK_EQ(remote2->reliability().maxPacketLifeTime->count(), 1234);
	CHECK(!remote2->reliability().maxRetransmits);
}

TEST(DataChannel, isOpen) {
	Loopback loopback;
	auto localremote = loopback.open("o");
	auto local = localremote.first;
	auto remote = localremote.second;
	CHECK(local->isOpen());
	CHECK(remote->isOpen());
	remote->close();
	CHECK(!remote->isOpen());
	CHECK(waitFor([&]() { return !local->isOpen(); }));
}

TEST(DataChannel, isClosed) {
	auto channel = makeStandalone();
	CHECK(!channel->isClosed());
	channel->close();
	CHECK(channel->isClosed());
}

TEST(DataChannel, maxMessageSize) {
	CHECK_EQ(makeStandalone()->maxMessageSize(), size_t(65536));
	Loopback loopback;
	auto localremote = loopback.open("m");
	auto local = localremote.first;
	auto remote = localremote.second;
	// Both peers announce the default local maximum
	CHECK_EQ(local->maxMessageSize(), size_t(256 * 1024));
	CHECK_EQ(remote->maxMessageSize(), size_t(256 * 1024));
}

TEST(DataChannel, send) {
	Loopback loopback;
	auto localremote = loopback.open("send");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::mutex mutex;
	std::vector<message_variant> received;
	remote->onMessage([&](message_variant m) {
		std::lock_guard lock(mutex);
		received.push_back(std::move(m));
	});
	CHECK(local->send(string("hello")));
	CHECK(local->send(binary{byte(1), byte(2), byte(3)}));
	const std::array<byte, 2> raw = {byte(9), byte(8)};
	CHECK(local->send(raw.data(), raw.size()));
	CHECK(local->sendBuffer(std::vector<uint16_t>{0x0102}));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return received.size() == 4;
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(std::get<string>(received[0]), string("hello"));
	CHECK_EQ(std::get<binary>(received[1]), (binary{byte(1), byte(2), byte(3)}));
	CHECK_EQ(std::get<binary>(received[2]), (binary{byte(9), byte(8)}));
	CHECK_EQ(std::get<binary>(received[3]).size(), size_t(2));
}

TEST(DataChannel, send_emptyMessages) {
	Loopback loopback;
	auto localremote = loopback.open("empty");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::mutex mutex;
	std::vector<message_variant> received;
	remote->onMessage([&](message_variant m) {
		std::lock_guard lock(mutex);
		received.push_back(std::move(m));
	});
	local->send(string());
	local->send(binary());
	local->send(string("end"));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return received.size() == 3;
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(std::get<string>(received[0]), string());
	CHECK_EQ(std::get<binary>(received[1]), binary());
	CHECK_EQ(std::get<string>(received[2]), string("end"));
}

TEST(DataChannel, send_maxMessageSize) {
	Loopback loopback;
	auto localremote = loopback.open("max");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::atomic<size_t> receivedSize = 0;
	remote->onMessage([&](message_variant m) { receivedSize = std::get<binary>(m).size(); });
	const size_t max = local->maxMessageSize();
	local->send(binary(max, byte(0xAB)));
	CHECK(waitFor([&]() { return receivedSize == max; }));
	CHECK_THROWS_AS(local->send(binary(max + 1)), std::invalid_argument);
}

TEST(DataChannel, send_receivePollingApi) {
	Loopback loopback;
	auto localremote = loopback.open("poll");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::atomic<int> available = 0;
	remote->onAvailable([&]() { ++available; });
	local->send(string("first"));
	local->send(string("second!"));
	CHECK(waitFor([&]() { return remote->availableAmount() == 12; }));
	CHECK_GE(available.load(), 1);
	auto peeked = remote->peek();
	CHECK(peeked);
	CHECK_EQ(std::get<string>(*peeked), string("first"));
	auto first = remote->receive();
	CHECK(first);
	CHECK_EQ(std::get<string>(*first), string("first"));
	auto second = remote->receive();
	CHECK(second);
	CHECK_EQ(std::get<string>(*second), string("second!"));
	CHECK(!remote->receive());
	CHECK_EQ(remote->availableAmount(), size_t(0));
}

TEST(DataChannel, send_bufferedAmountLow) {
	Loopback loopback;
	auto localremote = loopback.open("buffered");
	auto local = localremote.first;
	auto remote = localremote.second;
	std::atomic<size_t> received = 0;
	remote->onMessage([&](message_variant m) { received += std::get<binary>(m).size(); });
	std::atomic<int> low = 0;
	local->setBufferedAmountLowThreshold(0);
	local->onBufferedAmountLow([&]() { ++low; });

	const size_t chunk = 64 * 1024;
	const int count = 64;
	size_t maxBuffered = 0;
	for (int i = 0; i < count; ++i) {
		local->send(binary(chunk, byte(i)));
		maxBuffered = std::max(maxBuffered, local->bufferedAmount());
	}
	CHECK_GT(maxBuffered, size_t(0));
	CHECK(waitFor([&]() { return received == chunk * count; }));
	CHECK(waitFor([&]() { return local->bufferedAmount() == 0 && low >= 1; }));
}

TEST(DataChannel, send_negotiated) {
	Loopback loopback;
	DataChannelInit init;
	init.negotiated = true;
	init.id = 7;
	init.protocol = "neg";
	auto a = loopback.pc1->createDataChannel("negotiated", init);
	// Wait for the first negotiation to complete to avoid an offer glare
	CHECK(waitFor([&]() {
		return loopback.pc1->signalingState() == PeerConnection::SignalingState::Stable &&
		       loopback.pc2->signalingState() == PeerConnection::SignalingState::Stable &&
		       loopback.pc1->remoteDescription();
	}));
	auto b = loopback.pc2->createDataChannel("negotiated", init);
	std::atomic<bool> got = false;
	b->onMessage([&](message_variant m) { got = std::get<string>(m) == "ping"; });
	CHECK(waitFor([&]() { return a->isOpen() && b->isOpen(); }));
	CHECK(!loopback.remoteChannel()); // no in-band announcement
	a->send(string("ping"));
	CHECK(waitFor([&]() { return got.load(); }));
	CHECK_EQ(b->protocol(), string("neg"));
}

TEST(DataChannel, send_notOpen) {
	auto channel = makeStandalone();
	CHECK_THROWS_AS(channel->send(string("x")), std::runtime_error);
	const byte b{0};
	CHECK_THROWS_AS(channel->send(&b, 1), std::runtime_error);
	channel->close();
	CHECK_THROWS_AS(channel->send(string("x")), std::runtime_error);
}

TEST(DataChannel, send_fromMessageCallback) {
	// Echo from inside the callback must not deadlock
	Loopback loopback;
	auto localremote = loopback.open("echo");
	auto local = localremote.first;
	auto remote = localremote.second;
	weak_ptr<DataChannel> weakRemote = remote;
	remote->onMessage([weakRemote](message_variant m) {
		if (auto r = weakRemote.lock())
			r->send(std::move(m));
	});
	std::atomic<int> echoed = 0;
	local->onMessage([&](message_variant) { ++echoed; });
	for (int i = 0; i < 10; ++i)
		local->send(string("e"));
	CHECK(waitFor([&]() { return echoed == 10; }));
}

TEST(DataChannel, close_fromMessageCallback) {
	Loopback loopback;
	auto localremote = loopback.open("close-in-callback");
	auto local = localremote.first;
	auto remote = localremote.second;
	weak_ptr<DataChannel> weakRemote = remote;
	std::atomic<int> messages = 0;
	remote->onMessage([weakRemote, &messages](message_variant) {
		++messages;
		if (auto r = weakRemote.lock())
			r->close();
	});
	std::atomic<bool> localClosed = false;
	local->onClosed([&]() { localClosed = true; });
	local->send(string("bye"));
	CHECK(waitFor([&]() { return localClosed.load(); }));
	CHECK_EQ(messages.load(), 1);
	CHECK(remote->isClosed());
}
