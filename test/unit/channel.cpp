/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/channel.hpp"

#include "impl/channel.hpp"

#include <deque>
#include <stdexcept>

using namespace rtc;

namespace {

// Concrete implementation backed by a deque
struct FakeImpl final : impl::Channel {
	std::deque<message_variant> queue;

	optional<message_variant> receive() override {
		if (queue.empty())
			return nullopt;
		auto next = std::move(queue.front());
		queue.pop_front();
		return next;
	}

	optional<message_variant> peek() override {
		if (queue.empty())
			return nullopt;
		return queue.front();
	}

	size_t availableAmount() const override {
		size_t amount = 0;
		for (const auto &m : queue)
			amount += std::visit([](const auto &v) { return v.size(); }, m);
		return amount;
	}
};

// Concrete public channel which does not override maxMessageSize()
class TestChannel final : public rtc::Channel {
public:
	explicit TestChannel(shared_ptr<FakeImpl> impl) : rtc::Channel(impl) {}

	void close() override {}
	bool send(message_variant) override { return true; }
	bool send(const byte *, size_t) override { return true; }
	bool isOpen() const override { return true; }
	bool isClosed() const override { return false; }
};

struct Fixture {
	shared_ptr<FakeImpl> impl = std::make_shared<FakeImpl>();
	TestChannel channel{impl};
};

} // namespace

TEST(Channel, destructor) {
	auto impl = std::make_shared<FakeImpl>();
	int calls = 0;
	{
		TestChannel channel(impl);
		channel.onOpen([&]() { ++calls; });
		channel.onMessage([&](message_variant) { ++calls; });
	}
	// The impl outlives the wrapper but its callbacks are reset
	CHECK(!impl->openCallback);
	CHECK(!impl->messageCallback);
	impl->triggerOpen();
	CHECK_EQ(calls, 0);
}

TEST(Channel, constructor) {
	Fixture f;
	CHECK(f.channel.isOpen());
	CHECK_EQ(f.channel.bufferedAmount(), size_t(0));
	CHECK_EQ(f.channel.availableAmount(), size_t(0));
}

TEST(Channel, maxMessageSize) {
	Fixture f;
	CHECK_EQ(f.channel.maxMessageSize(), size_t(0)); // base implementation
}

TEST(Channel, bufferedAmount) {
	Fixture f;
	f.impl->triggerBufferedAmount(1234);
	CHECK_EQ(f.channel.bufferedAmount(), size_t(1234));
	f.impl->triggerBufferedAmount(0);
	CHECK_EQ(f.channel.bufferedAmount(), size_t(0));
}

TEST(Channel, onOpen) {
	Fixture f;
	int opened = 0;
	f.channel.onOpen([&]() { ++opened; });
	f.impl->triggerOpen();
	CHECK_EQ(opened, 1);
}

TEST(Channel, onOpen_replaysMissedOpen) {
	Fixture f;
	f.impl->triggerOpen();
	int opened = 0;
	f.channel.onOpen([&]() { ++opened; });
	CHECK_EQ(opened, 1);
	f.channel.onOpen([&]() { ++opened; }); // replayed only once
	CHECK_EQ(opened, 1);
}

TEST(Channel, onClosed) {
	Fixture f;
	int closed = 0;
	f.channel.onClosed([&]() { ++closed; });
	f.impl->triggerClosed();
	CHECK_EQ(closed, 1);
}

TEST(Channel, onError) {
	Fixture f;
	string error;
	f.channel.onError([&](string e) { error = e; });
	f.impl->triggerError("failure");
	CHECK_EQ(error, string("failure"));
}

TEST(Channel, onMessage) {
	Fixture f;
	f.impl->queue.push_back(string("queued"));
	f.impl->triggerOpen();
	std::vector<message_variant> received;
	// Setting the callback flushes pending messages
	f.channel.onMessage([&](message_variant m) { received.push_back(std::move(m)); });
	CHECK_EQ(received.size(), size_t(1));
	CHECK_EQ(std::get<string>(received[0]), string("queued"));

	f.impl->queue.push_back(binary{byte(7)});
	f.impl->triggerAvailable(1);
	CHECK_EQ(received.size(), size_t(2));
	CHECK_EQ(std::get<binary>(received[1]), binary{byte(7)});
}

TEST(Channel, onMessage_beforeOpen) {
	Fixture f;
	f.impl->queue.push_back(string("queued"));
	int count = 0;
	f.channel.onMessage([&](message_variant) { ++count; });
	CHECK_EQ(count, 0); // not open: kept in queue
	CHECK_EQ(f.channel.availableAmount(), size_t(6));
	f.impl->triggerOpen();
	CHECK_EQ(count, 1);
}

TEST(Channel, onMessage_binaryAndString) {
	Fixture f;
	f.impl->triggerOpen();
	f.impl->queue.push_back(string("text"));
	f.impl->queue.push_back(binary{byte(1), byte(2)});
	std::vector<string> strings;
	std::vector<binary> binaries;
	f.channel.onMessage([&](binary b) { binaries.push_back(std::move(b)); },
	                    [&](string s) { strings.push_back(std::move(s)); });
	CHECK_EQ(strings, (std::vector<string>{"text"}));
	CHECK_EQ(binaries.size(), size_t(1));
	CHECK_EQ(binaries[0], (binary{byte(1), byte(2)}));
}

TEST(Channel, onMessage_unset) {
	Fixture f;
	f.impl->triggerOpen();
	f.channel.onMessage(nullptr);
	f.impl->queue.push_back(string("kept"));
	f.impl->triggerAvailable(1);
	CHECK_EQ(f.channel.availableAmount(), size_t(4));
}

TEST(Channel, onBufferedAmountLow) {
	Fixture f;
	int low = 0;
	f.channel.onBufferedAmountLow([&]() { ++low; });
	f.impl->triggerBufferedAmount(10);
	f.impl->triggerBufferedAmount(0);
	CHECK_EQ(low, 1);
}

TEST(Channel, setBufferedAmountLowThreshold) {
	Fixture f;
	int low = 0;
	f.channel.onBufferedAmountLow([&]() { ++low; });
	f.channel.setBufferedAmountLowThreshold(500);
	f.impl->triggerBufferedAmount(1000);
	f.impl->triggerBufferedAmount(600);
	CHECK_EQ(low, 0);
	f.impl->triggerBufferedAmount(500);
	CHECK_EQ(low, 1);
	CHECK_EQ(f.impl->bufferedAmountLowThreshold.load(), size_t(500));
}

TEST(Channel, resetCallbacks) {
	Fixture f;
	int calls = 0;
	f.channel.onOpen([&]() { ++calls; });
	f.channel.onClosed([&]() { ++calls; });
	f.channel.onError([&](string) { ++calls; });
	f.channel.onMessage([&](message_variant) { ++calls; });
	f.channel.onBufferedAmountLow([&]() { ++calls; });
	f.channel.onAvailable([&]() { ++calls; });
	f.channel.resetCallbacks();
	f.impl->triggerOpen();
	f.impl->triggerClosed();
	f.impl->triggerError("e");
	f.impl->triggerBufferedAmount(1);
	f.impl->triggerBufferedAmount(0);
	f.impl->queue.push_back(string("m"));
	f.impl->triggerAvailable(1);
	CHECK_EQ(calls, 0);
}

TEST(Channel, receive) {
	Fixture f;
	CHECK(!f.channel.receive());
	f.impl->queue.push_back(string("a"));
	f.impl->queue.push_back(binary{byte(2)});
	auto first = f.channel.receive();
	CHECK(first);
	CHECK_EQ(std::get<string>(*first), string("a"));
	auto second = f.channel.receive();
	CHECK(second);
	CHECK_EQ(std::get<binary>(*second), binary{byte(2)});
	CHECK(!f.channel.receive());
}

TEST(Channel, peek) {
	Fixture f;
	CHECK(!f.channel.peek());
	f.impl->queue.push_back(string("p"));
	auto peeked = f.channel.peek();
	CHECK(peeked);
	CHECK_EQ(std::get<string>(*peeked), string("p"));
	CHECK_EQ(f.impl->queue.size(), size_t(1));
}

TEST(Channel, availableAmount) {
	Fixture f;
	f.impl->queue.push_back(string("abc"));
	f.impl->queue.push_back(binary(10));
	CHECK_EQ(f.channel.availableAmount(), size_t(13));
}

TEST(Channel, onAvailable) {
	Fixture f;
	int available = 0;
	f.channel.onAvailable([&]() { ++available; });
	f.impl->triggerAvailable(1);
	f.impl->triggerAvailable(2);
	CHECK_EQ(available, 1);
}
