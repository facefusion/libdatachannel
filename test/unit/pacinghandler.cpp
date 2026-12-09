/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/pacinghandler.hpp"

#include "impl/init.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std::chrono_literals;

namespace {

// Collects messages sent from the thread pool (shared so it outlives late sends)
struct Sink : std::enable_shared_from_this<Sink> {
	std::mutex mutex;
	std::vector<message_ptr> sent;

	message_callback callback() {
		return [self = shared_from_this()](message_ptr m) {
			std::lock_guard lock(self->mutex);
			self->sent.push_back(std::move(m));
		};
	}

	size_t count() {
		std::lock_guard lock(mutex);
		return sent.size();
	}
};

bool waitFor(const std::function<bool()> &condition, std::chrono::milliseconds timeout = 2000ms) {
	auto end = std::chrono::steady_clock::now() + timeout;
	while (!condition()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(1ms);
	}
	return true;
}

message_vector packets(int count, size_t size) {
	message_vector result;
	for (int i = 0; i < count; ++i)
		result.push_back(make_message(binary(size, byte(i))));
	return result;
}

} // namespace

TEST(PacingHandler, constructor) {
	auto token = impl::Init::Instance().token(); // thread pool
	auto sink = std::make_shared<Sink>();
	auto handler = std::make_shared<PacingHandler>(8e9, 5ms);
	auto messages = packets(3, 100);
	auto first = messages[0];
	handler->outgoing(messages, sink->callback());
	CHECK(messages.empty()); // taken over by the handler
	CHECK(waitFor([&] { return sink->count() == 3; }));
	CHECK(sink->sent[0] == first);
	CHECK_EQ(std::to_integer<int>((*sink->sent[2])[0]), 2); // order preserved
}

TEST(PacingHandler, setBitrate) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	// 8 kbit/s with a 10 ms interval: 10 bytes of budget per interval
	auto handler = std::make_shared<PacingHandler>(8000, 10ms);
	auto messages = packets(20, 100);
	handler->outgoing(messages, sink->callback());
	// The first packet goes out on the initial budget, the rest is paced
	CHECK(waitFor([&] { return sink->count() >= 1; }));
	std::this_thread::sleep_for(30ms);
	CHECK_LT(sink->count(), size_t(20));

	handler->setBitrate(8e9);
	CHECK(waitFor([&] { return sink->count() == 20; }));
}

TEST(PacingHandler, setMaxQueueAmount) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	std::atomic<int> overflows = 0;
	auto handler = std::make_shared<PacingHandler>(8, 50ms); // almost nothing is sent
	handler->onOverflow([&] { ++overflows; });
	handler->setMaxQueueAmount(3);
	auto messages = packets(10, 100);
	handler->outgoing(messages, sink->callback());
	CHECK(messages.empty());
	CHECK_EQ(overflows.load(), 1);

	handler->setMaxQueueAmount(0); // unlimited
	messages = packets(10, 100);
	handler->outgoing(messages, sink->callback());
	CHECK_EQ(overflows.load(), 1);
}

TEST(PacingHandler, onOverflow) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	std::atomic<int> overflows = 0;
	auto handler = std::make_shared<PacingHandler>(8, 50ms, 2);
	// No callback set yet: overflow is silent
	auto messages = packets(3, 10);
	CHECK_NOTHROW(handler->outgoing(messages, sink->callback()));

	handler->onOverflow([&] { ++overflows; });
	messages = packets(3, 10);
	handler->outgoing(messages, sink->callback());
	CHECK_EQ(overflows.load(), 1);

	// Dropped packets are never sent: at most the 2 queued ones
	handler->setBitrate(8e9);
	CHECK(waitFor([&] { return sink->count() == 2; }));
	std::this_thread::sleep_for(20ms);
	CHECK_EQ(sink->count(), size_t(2));
}

TEST(PacingHandler, schedule) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	auto handler = std::make_shared<PacingHandler>(8e9, 1ms);
	// Repeated calls while a run is pending do not lose packets
	for (int i = 0; i < 50; ++i) {
		auto messages = packets(1, 10);
		handler->outgoing(messages, sink->callback());
	}
	CHECK(waitFor([&] { return sink->count() == 50; }));
}

TEST(PacingHandler, run) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	// 80 kbit/s, 20 ms interval: 200 bytes of budget per run, packets of 100 bytes
	auto handler = std::make_shared<PacingHandler>(80000, 20ms);
	auto messages = packets(10, 100);
	auto start = std::chrono::steady_clock::now();
	handler->outgoing(messages, sink->callback());
	CHECK(waitFor([&] { return sink->count() == 10; }));
	auto elapsed = std::chrono::steady_clock::now() - start;
	// 1000 bytes at 10000 bytes/s: around 100 ms minus the initial budget
	CHECK_GE(elapsed, 40ms);
}

TEST(PacingHandler, run_destroyedHandler) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	auto handler = std::make_shared<PacingHandler>(8, 10ms);
	auto messages = packets(5, 100);
	handler->outgoing(messages, sink->callback());
	handler.reset(); // pending runs must not touch the destroyed handler
	std::this_thread::sleep_for(30ms);
	CHECK_LE(sink->count(), size_t(1));
}

TEST(PacingHandler, outgoing) {
	auto token = impl::Init::Instance().token();
	auto sink = std::make_shared<Sink>();
	auto handler = std::make_shared<PacingHandler>(8e9, 5ms);
	message_vector empty;
	handler->outgoing(empty, sink->callback());
	auto control = make_message(binary(4), Message::Control);
	message_vector messages = {control};
	handler->outgoing(messages, sink->callback());
	CHECK(waitFor([&] { return sink->count() == 1; }));
	CHECK(sink->sent[0] == control);
}

#endif
