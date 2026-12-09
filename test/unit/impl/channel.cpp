/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/channel.hpp"

#include <deque>
#include <limits>
#include <stdexcept>

using namespace rtc;
using namespace rtc::impl;

namespace {

// Minimal concrete channel backed by a deque of strings
struct FakeChannel final : Channel {
	std::deque<string> queue;

	optional<message_variant> receive() override {
		if (queue.empty())
			return nullopt;
		string next = std::move(queue.front());
		queue.pop_front();
		return message_variant(std::move(next));
	}

	optional<message_variant> peek() override {
		if (queue.empty())
			return nullopt;
		return message_variant(queue.front());
	}

	size_t availableAmount() const override {
		size_t amount = 0;
		for (const auto &s : queue)
			amount += s.size();
		return amount;
	}

	bool openTriggered() const { return mOpenTriggered; }
};

} // namespace

TEST(Channel, triggerOpen) {
	FakeChannel channel;
	int opened = 0;
	channel.openCallback = [&]() { ++opened; };
	channel.triggerOpen();
	CHECK_EQ(opened, 1);
	CHECK(channel.openTriggered());
}

TEST(Channel, triggerOpen_storedUntilCallbackSet) {
	FakeChannel channel;
	channel.triggerOpen();
	int opened = 0;
	channel.openCallback = [&]() { ++opened; };
	CHECK_EQ(opened, 1);
}

TEST(Channel, triggerOpen_flushesPendingMessages) {
	FakeChannel channel;
	channel.queue = {"a", "b"};
	std::vector<string> received;
	channel.messageCallback = [&](message_variant m) { received.push_back(std::get<string>(m)); };
	channel.triggerOpen();
	CHECK_EQ(received, (std::vector<string>{"a", "b"}));
	CHECK(channel.queue.empty());
}

TEST(Channel, triggerOpen_callbackThrows) {
	FakeChannel channel;
	channel.queue = {"a"};
	int received = 0;
	channel.openCallback = []() { throw std::runtime_error("open"); };
	channel.messageCallback = [&](message_variant) { ++received; };
	CHECK_NOTHROW(channel.triggerOpen());
	CHECK_EQ(received, 1);
}

TEST(Channel, triggerClosed) {
	FakeChannel channel;
	int closed = 0;
	channel.closedCallback = [&]() { ++closed; };
	channel.triggerClosed();
	CHECK_EQ(closed, 1);
}

TEST(Channel, triggerClosed_callbackThrows) {
	FakeChannel channel;
	channel.closedCallback = []() { throw std::runtime_error("closed"); };
	CHECK_NOTHROW(channel.triggerClosed());
}

TEST(Channel, triggerError) {
	FakeChannel channel;
	string error;
	channel.errorCallback = [&](string e) { error = std::move(e); };
	channel.triggerError("boom");
	CHECK_EQ(error, string("boom"));
}

TEST(Channel, triggerError_storedUntilCallbackSet) {
	FakeChannel channel;
	channel.triggerError("early");
	string error;
	channel.errorCallback = [&](string e) { error = std::move(e); };
	CHECK_EQ(error, string("early"));
}

TEST(Channel, triggerError_callbackThrows) {
	FakeChannel channel;
	channel.errorCallback = [](string) { throw std::runtime_error("error"); };
	CHECK_NOTHROW(channel.triggerError("x"));
}

TEST(Channel, triggerAvailable) {
	FakeChannel channel;
	int available = 0;
	channel.availableCallback = [&]() { ++available; };
	channel.triggerAvailable(1);
	CHECK_EQ(available, 1);
	// Only the transition from empty to one message is signaled
	channel.triggerAvailable(2);
	channel.triggerAvailable(0);
	CHECK_EQ(available, 1);
}

TEST(Channel, triggerAvailable_flushesWhenOpen) {
	FakeChannel channel;
	std::vector<string> received;
	channel.messageCallback = [&](message_variant m) { received.push_back(std::get<string>(m)); };
	channel.queue = {"x"};
	channel.triggerAvailable(1);
	CHECK(received.empty()); // not open yet
	channel.triggerOpen();
	CHECK_EQ(received, (std::vector<string>{"x"}));
	channel.queue = {"y"};
	channel.triggerAvailable(1);
	CHECK_EQ(received, (std::vector<string>{"x", "y"}));
}

TEST(Channel, triggerAvailable_callbackThrows) {
	FakeChannel channel;
	channel.availableCallback = []() { throw std::runtime_error("available"); };
	CHECK_NOTHROW(channel.triggerAvailable(1));
}

TEST(Channel, triggerBufferedAmount) {
	FakeChannel channel;
	int low = 0;
	channel.bufferedAmountLowCallback = [&]() { ++low; };
	channel.bufferedAmountLowThreshold = 100;

	channel.triggerBufferedAmount(150);
	CHECK_EQ(channel.bufferedAmount.load(), size_t(150));
	CHECK_EQ(low, 0);

	channel.triggerBufferedAmount(120); // still above
	CHECK_EQ(low, 0);

	channel.triggerBufferedAmount(100); // crossing to exactly the threshold
	CHECK_EQ(low, 1);
	CHECK_EQ(channel.bufferedAmount.load(), size_t(100));

	channel.triggerBufferedAmount(50); // already below, no new crossing
	CHECK_EQ(low, 1);

	channel.triggerBufferedAmount(101);
	channel.triggerBufferedAmount(0);
	CHECK_EQ(low, 2);
}

TEST(Channel, triggerBufferedAmount_zeroThreshold) {
	FakeChannel channel;
	int low = 0;
	channel.bufferedAmountLowCallback = [&]() { ++low; };
	channel.triggerBufferedAmount(0);
	CHECK_EQ(low, 0);
	channel.triggerBufferedAmount(1);
	channel.triggerBufferedAmount(0);
	CHECK_EQ(low, 1);
}

TEST(Channel, triggerBufferedAmount_maxValues) {
	FakeChannel channel;
	int low = 0;
	channel.bufferedAmountLowCallback = [&]() { ++low; };
	channel.bufferedAmountLowThreshold = std::numeric_limits<size_t>::max();
	channel.triggerBufferedAmount(std::numeric_limits<size_t>::max());
	CHECK_EQ(low, 0); // previous 0 is not above threshold
	channel.bufferedAmountLowThreshold = std::numeric_limits<size_t>::max() - 1;
	channel.triggerBufferedAmount(0);
	CHECK_EQ(low, 1);
}

TEST(Channel, triggerBufferedAmount_callbackThrows) {
	FakeChannel channel;
	channel.bufferedAmountLowCallback = []() { throw std::runtime_error("low"); };
	channel.triggerBufferedAmount(10);
	CHECK_NOTHROW(channel.triggerBufferedAmount(0));
	CHECK_EQ(channel.bufferedAmount.load(), size_t(0));
}

TEST(Channel, flushPendingMessages) {
	FakeChannel channel;
	channel.queue = {"1", "2", "3"};
	std::vector<string> received;
	channel.messageCallback = [&](message_variant m) { received.push_back(std::get<string>(m)); };

	channel.flushPendingMessages(); // not open: nothing delivered
	CHECK(received.empty());
	CHECK_EQ(channel.queue.size(), size_t(3));

	channel.triggerOpen();
	CHECK_EQ(received, (std::vector<string>{"1", "2", "3"}));
}

TEST(Channel, flushPendingMessages_withoutCallback) {
	FakeChannel channel;
	channel.triggerOpen();
	channel.queue = {"kept"};
	channel.flushPendingMessages();
	CHECK_EQ(channel.queue.size(), size_t(1)); // nothing consumed without a message callback
}

TEST(Channel, flushPendingMessages_callbackThrows) {
	FakeChannel channel;
	channel.triggerOpen();
	channel.queue = {"1", "2"};
	int count = 0;
	channel.messageCallback = [&](message_variant) {
		++count;
		throw std::runtime_error("message");
	};
	CHECK_NOTHROW(channel.flushPendingMessages());
	CHECK_EQ(count, 2); // an exception does not stop the flush
}

TEST(Channel, flushPendingMessages_callbackUnsetsItself) {
	FakeChannel channel;
	channel.triggerOpen();
	channel.queue = {"1", "2", "3"};
	int count = 0;
	// The callback mutex is recursive, so resetting from inside must not deadlock
	channel.messageCallback = [&channel, &count](message_variant) {
		++count;
		channel.messageCallback = nullptr;
	};
	channel.flushPendingMessages();
	CHECK_EQ(count, 1);
	CHECK_EQ(channel.queue.size(), size_t(2));
}

TEST(Channel, resetOpenCallback) {
	FakeChannel channel;
	int opened = 0;
	channel.openCallback = [&]() { ++opened; };
	channel.triggerOpen();
	channel.resetOpenCallback();
	CHECK(!channel.openTriggered());
	CHECK(!channel.openCallback);

	// Messages are not flushed any more until reopened
	std::vector<string> received;
	channel.messageCallback = [&](message_variant m) { received.push_back(std::get<string>(m)); };
	channel.queue = {"x"};
	channel.flushPendingMessages();
	CHECK(received.empty());
	CHECK_EQ(opened, 1);
}

TEST(Channel, resetCallbacks) {
	FakeChannel channel;
	int calls = 0;
	channel.openCallback = [&]() { ++calls; };
	channel.closedCallback = [&]() { ++calls; };
	channel.errorCallback = [&](string) { ++calls; };
	channel.availableCallback = [&]() { ++calls; };
	channel.bufferedAmountLowCallback = [&]() { ++calls; };
	channel.messageCallback = [&](message_variant) { ++calls; };
	channel.triggerOpen();
	CHECK_EQ(calls, 1);

	channel.resetCallbacks();
	CHECK(!channel.openTriggered());
	CHECK(!channel.openCallback);
	CHECK(!channel.closedCallback);
	CHECK(!channel.errorCallback);
	CHECK(!channel.availableCallback);
	CHECK(!channel.bufferedAmountLowCallback);
	CHECK(!channel.messageCallback);
	CHECK_EQ(calls, 1);
}
