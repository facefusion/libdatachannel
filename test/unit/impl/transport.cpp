/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/transport.hpp"

#include <stdexcept>
#include <vector>

using namespace rtc;
using namespace rtc::impl;

namespace {

// Exposes the protected interface and records what passes through it
class Probe : public Transport {
public:
	using Transport::Transport;

	using Transport::changeState;
	using Transport::recv;

	void incoming(message_ptr message) override {
		++incomingCount;
		Transport::incoming(std::move(message));
	}

	bool outgoing(message_ptr message) override {
		++outgoingCount;
		return Transport::outgoing(std::move(message));
	}

	bool callIncoming(message_ptr message) {
		Transport::incoming(std::move(message));
		return true;
	}
	bool callOutgoing(message_ptr message) { return Transport::outgoing(std::move(message)); }

	int incomingCount = 0;
	int outgoingCount = 0;
};

// Lowest layer: records sent messages and counts stop() calls
class Sink : public Transport {
public:
	using Transport::recv;

	bool send(message_ptr message) override {
		sent.push_back(std::move(message));
		return result;
	}

	void stop() override {
		++stopCount;
		Transport::stop();
	}

	std::vector<message_ptr> sent;
	bool result = true;
	int stopCount = 0;
};

message_ptr text(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size(), Message::String);
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

} // namespace

TEST(Transport, constructor) {
	Transport transport;
	CHECK(transport.state() == Transport::State::Disconnected);
	CHECK(!transport.send(text("x"))); // no lower transport
}

TEST(Transport, constructor_withCallback) {
	std::vector<Transport::State> states;
	auto probe = std::make_shared<Probe>(nullptr, [&](Transport::State s) { states.push_back(s); });
	probe->changeState(Transport::State::Connecting);
	CHECK_EQ(states.size(), size_t(1));
	CHECK(states[0] == Transport::State::Connecting);
}

TEST(Transport, destructor) {
	auto sink = std::make_shared<Sink>();
	{
		Probe probe(sink);
		probe.registerIncoming();
	}
	// The upper layer stops its lower layer and unregisters from it
	CHECK_EQ(sink->stopCount, 1);
	sink->recv(text("late")); // must not reach the destroyed upper layer
}

TEST(Transport, registerIncoming) {
	auto sink = std::make_shared<Sink>();
	auto probe = std::make_shared<Probe>(sink);
	std::vector<string> received;
	probe->onRecv([&](message_ptr m) { received.push_back(str(m)); });
	probe->registerIncoming();
	sink->recv(text("hello"));
	CHECK_EQ(probe->incomingCount, 1);
	CHECK_EQ(received.size(), size_t(1));
	CHECK_EQ(received[0], string("hello"));
}

TEST(Transport, registerIncoming_withoutLower) {
	Probe probe;
	CHECK_NOTHROW(probe.registerIncoming());
	CHECK_NOTHROW(probe.unregisterIncoming());
}

TEST(Transport, unregisterIncoming) {
	auto sink = std::make_shared<Sink>();
	auto probe = std::make_shared<Probe>(sink);
	probe->registerIncoming();
	probe->unregisterIncoming();
	sink->recv(text("dropped"));
	CHECK_EQ(probe->incomingCount, 0);
}

TEST(Transport, state) {
	Probe probe;
	CHECK(probe.state() == Transport::State::Disconnected);
	for (auto s : {Transport::State::Connecting, Transport::State::Connected,
	               Transport::State::Completed, Transport::State::Failed,
	               Transport::State::Disconnected}) {
		probe.changeState(s);
		CHECK(probe.state() == s);
	}
}

TEST(Transport, onRecv) {
	Probe probe;
	std::vector<string> received;
	probe.onRecv([&](message_ptr m) { received.push_back(m ? str(m) : string("null")); });
	probe.recv(text("a"));
	probe.recv(nullptr);
	CHECK_EQ(received.size(), size_t(2));
	CHECK_EQ(received[0], string("a"));
	CHECK_EQ(received[1], string("null"));
}

TEST(Transport, onRecv_replaysPending) {
	Probe probe;
	probe.recv(text("1"));
	probe.recv(text("2"));
	std::vector<string> received;
	probe.onRecv([&](message_ptr m) { received.push_back(str(m)); });
	CHECK_EQ(received.size(), size_t(2));
	CHECK_EQ(received[0], string("1"));
	CHECK_EQ(received[1], string("2"));

	// Replayed only once
	probe.onRecv([&](message_ptr m) { received.push_back(str(m)); });
	CHECK_EQ(received.size(), size_t(2));
}

TEST(Transport, onRecv_pendingIsBounded) {
	Probe probe;
	for (int i = 0; i < 20; ++i)
		probe.recv(text(std::to_string(i)));

	std::vector<string> received;
	probe.onRecv([&](message_ptr m) { received.push_back(str(m)); });
	CHECK_EQ(received.size(), size_t(8)); // oldest 8 are kept, the rest is dropped
	CHECK_EQ(received.front(), string("0"));
	CHECK_EQ(received.back(), string("7"));
}

TEST(Transport, onRecv_nullClearsPending) {
	Probe probe;
	probe.recv(text("x"));
	probe.onRecv(nullptr);
	int count = 0;
	probe.onRecv([&](message_ptr) { ++count; });
	CHECK_EQ(count, 0);
}

TEST(Transport, onRecv_replayCallbackThrows) {
	Probe probe;
	probe.recv(text("1"));
	probe.recv(text("2"));
	int count = 0;
	CHECK_NOTHROW(probe.onRecv([&](message_ptr) {
		++count;
		throw std::runtime_error("callback failure");
	}));
	CHECK_EQ(count, 2); // every pending message is replayed despite the exceptions
}

TEST(Transport, onStateChange) {
	Probe probe;
	std::vector<Transport::State> states;
	probe.onStateChange([&](Transport::State s) { states.push_back(s); });
	probe.changeState(Transport::State::Connecting);
	probe.changeState(Transport::State::Connected);
	CHECK_EQ(states.size(), size_t(2));
	CHECK(states[1] == Transport::State::Connected);

	probe.onStateChange(nullptr);
	probe.changeState(Transport::State::Failed);
	CHECK_EQ(states.size(), size_t(2));
	CHECK(probe.state() == Transport::State::Failed);
}

TEST(Transport, start) {
	auto sink = std::make_shared<Sink>();
	auto probe = std::make_shared<Probe>(sink);
	probe->start(); // registers incoming
	sink->recv(text("x"));
	CHECK_EQ(probe->incomingCount, 1);
}

TEST(Transport, stop) {
	auto sink = std::make_shared<Sink>();
	auto probe = std::make_shared<Probe>(sink);
	probe->start();
	probe->stop(); // unregisters incoming
	sink->recv(text("x"));
	CHECK_EQ(probe->incomingCount, 0);
}

TEST(Transport, send) {
	auto sink = std::make_shared<Sink>();
	auto probe = std::make_shared<Probe>(sink);
	CHECK(probe->send(text("payload")));
	CHECK_EQ(probe->outgoingCount, 1);
	CHECK_EQ(sink->sent.size(), size_t(1));
	CHECK_EQ(str(sink->sent[0]), string("payload"));

	sink->result = false;
	CHECK(!probe->send(text("again"))); // result of the lower layer is forwarded
}

TEST(Transport, recv) {
	Probe probe;
	int count = 0;
	probe.onRecv([&](message_ptr m) {
		++count;
		if (m && m->size() == 1)
			throw std::runtime_error("callback failure");
	});
	CHECK_NOTHROW(probe.recv(text("x"))); // exception from the callback is swallowed
	probe.recv(text("xy"));
	CHECK_EQ(count, 2);
}

TEST(Transport, changeState) {
	Probe probe;
	int count = 0;
	probe.onStateChange([&](Transport::State) {
		++count;
		throw std::runtime_error("callback failure");
	});
	CHECK_NOTHROW(probe.changeState(Transport::State::Connected));
	probe.changeState(Transport::State::Connected); // unchanged: no callback
	CHECK_EQ(count, 1);
}

TEST(Transport, incoming) {
	Probe probe;
	std::vector<string> received;
	probe.onRecv([&](message_ptr m) { received.push_back(str(m)); });
	probe.callIncoming(text("up"));
	CHECK_EQ(received.size(), size_t(1));
	CHECK_EQ(received[0], string("up"));
}

TEST(Transport, outgoing) {
	Probe orphan;
	CHECK(!orphan.callOutgoing(text("x"))); // no lower layer

	auto sink = std::make_shared<Sink>();
	Probe probe(sink);
	CHECK(probe.callOutgoing(text("down")));
	CHECK_EQ(str(sink->sent.at(0)), string("down"));
}
