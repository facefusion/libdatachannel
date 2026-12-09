/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/queue.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 2s) {
	const auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > deadline)
			return false;
		std::this_thread::sleep_for(1ms);
	}
	return true;
}

} // namespace

TEST(Queue, constructor) {
	Queue<int> queue;
	CHECK(queue.empty());
	CHECK(!queue.full());
	CHECK(queue.running());
	CHECK_EQ(queue.size(), size_t(0));
	CHECK_EQ(queue.amount(), size_t(0));
}

TEST(Queue, constructor_amountFunction) {
	Queue<string> queue(0, [](const string &s) { return s.size(); });
	queue.push("abc");
	queue.push("de");
	CHECK_EQ(queue.size(), size_t(2));
	CHECK_EQ(queue.amount(), size_t(5));
}

TEST(Queue, destructor) {
	std::atomic<bool> done = false;
	std::thread producer;
	{
		auto queue = std::make_unique<Queue<int>>(1);
		queue->push(1);
		producer = std::thread([&]() {
			queue->push(2); // blocks until the queue is stopped
			done = true;
		});
		std::this_thread::sleep_for(10ms);
		CHECK(!done);
		queue->stop(); // the destructor calls stop() as well, stop explicitly to join safely
		producer.join();
	}
	CHECK(done);
}

TEST(Queue, destructor_releasesElements) {
	auto element = std::make_shared<int>(1);
	{
		Queue<std::shared_ptr<int>> queue;
		queue.push(element);
		queue.push(element);
		CHECK_EQ(element.use_count(), long(3));
	}
	CHECK_EQ(element.use_count(), long(1));
}

TEST(Queue, stop) {
	Queue<int> queue;
	queue.push(1);
	queue.stop();
	CHECK(queue.running()); // still running while elements are left
	queue.push(2);          // ignored after stop
	CHECK(!queue.tryPush(3));
	CHECK_EQ(queue.size(), size_t(1));
	CHECK_EQ(queue.pop(), optional<int>(1));
	CHECK(!queue.running());
	CHECK_EQ(queue.pop(), optional<int>());
}

TEST(Queue, stop_wakesBlockedProducers) {
	Queue<int> queue(1);
	queue.push(0);
	std::atomic<int> returned = 0;
	std::vector<std::thread> producers;
	for (int i = 0; i < 4; ++i)
		producers.emplace_back([&, i]() {
			queue.push(i + 1);
			++returned;
		});
	std::this_thread::sleep_for(10ms);
	CHECK_EQ(returned.load(), 0);
	queue.stop();
	for (auto &t : producers)
		t.join();
	CHECK_EQ(returned.load(), 4);
	CHECK_EQ(queue.size(), size_t(1));
}

TEST(Queue, running) {
	Queue<int> queue;
	CHECK(queue.running());
	queue.stop();
	CHECK(!queue.running());
}

TEST(Queue, empty) {
	Queue<int> queue;
	CHECK(queue.empty());
	queue.push(1);
	CHECK(!queue.empty());
	queue.pop();
	CHECK(queue.empty());
}

TEST(Queue, full) {
	Queue<int> queue(2);
	CHECK(!queue.full());
	queue.push(1);
	CHECK(!queue.full());
	queue.push(2);
	CHECK(queue.full());
	queue.pop();
	CHECK(!queue.full());
}

TEST(Queue, full_unlimited) {
	Queue<int> queue(0);
	for (int i = 0; i < 10000; ++i)
		queue.push(i);
	CHECK(!queue.full());
	CHECK_EQ(queue.size(), size_t(10000));
}

TEST(Queue, full_limitCountsElementsNotAmount) {
	Queue<string> queue(2, [](const string &s) { return s.size(); });
	CHECK(queue.tryPush(string(1000, 'x')));
	CHECK(!queue.full());
	CHECK(queue.tryPush("y"));
	CHECK(queue.full());
	CHECK_EQ(queue.amount(), size_t(1001));
}

TEST(Queue, size) {
	Queue<int> queue;
	for (int i = 0; i < 5; ++i)
		queue.push(i);
	CHECK_EQ(queue.size(), size_t(5));
	queue.pop();
	CHECK_EQ(queue.size(), size_t(4));
}

TEST(Queue, amount) {
	Queue<int> queue;
	queue.push(7);
	queue.push(8);
	CHECK_EQ(queue.amount(), size_t(2)); // default amount function counts 1 per element
	queue.pop();
	CHECK_EQ(queue.amount(), size_t(1));
}

TEST(Queue, amount_tracksExchangeAsIs) {
	// exchange() swaps the front element without updating the amount
	Queue<string> queue(0, [](const string &s) { return s.size(); });
	queue.push("abcd");
	CHECK_EQ(queue.exchange("ab"), optional<string>("abcd"));
	CHECK_EQ(queue.amount(), size_t(4));
	queue.pop(); // subtracts the size of the exchanged element
	CHECK_EQ(queue.amount(), size_t(2));
}

TEST(Queue, push) {
	Queue<int> queue;
	queue.push(1);
	queue.push(2);
	queue.push(3);
	CHECK_EQ(queue.pop(), optional<int>(1));
	CHECK_EQ(queue.pop(), optional<int>(2));
	CHECK_EQ(queue.pop(), optional<int>(3));
}

TEST(Queue, push_moveOnly) {
	Queue<std::unique_ptr<int>> queue;
	queue.push(std::make_unique<int>(42));
	auto element = queue.pop();
	CHECK(element.has_value());
	CHECK_EQ(**element, 42);
}

TEST(Queue, push_blocksWhenFull) {
	Queue<int> queue(1);
	queue.push(1);
	std::atomic<bool> pushed = false;
	std::thread producer([&]() {
		queue.push(2);
		pushed = true;
	});
	std::this_thread::sleep_for(10ms);
	CHECK(!pushed);
	CHECK_EQ(queue.pop(), optional<int>(1));
	CHECK(waitFor([&]() { return pushed.load(); }));
	producer.join();
	CHECK_EQ(queue.pop(), optional<int>(2));
}

TEST(Queue, push_multipleProducersConsumers) {
	const int producers = 4;
	const int perProducer = 2000;
	Queue<int> queue(16);
	std::atomic<long long> sum = 0;
	std::atomic<int> consumed = 0;
	std::vector<std::thread> threads;
	for (int p = 0; p < producers; ++p)
		threads.emplace_back([&, p]() {
			for (int i = 0; i < perProducer; ++i)
				queue.push(p * perProducer + i);
		});
	for (int c = 0; c < 3; ++c)
		threads.emplace_back([&]() {
			while (consumed < producers * perProducer) {
				if (auto element = queue.pop()) {
					sum += *element;
					++consumed;
				} else {
					std::this_thread::yield();
				}
			}
		});
	for (auto &t : threads)
		t.join();

	const long long n = producers * perProducer;
	CHECK_EQ(consumed.load(), producers * perProducer);
	CHECK_EQ(sum.load(), n * (n - 1) / 2);
	CHECK(queue.empty());
	CHECK_EQ(queue.amount(), size_t(0));
}

TEST(Queue, tryPush) {
	Queue<int> queue(2);
	CHECK(queue.tryPush(1));
	CHECK(queue.tryPush(2));
	CHECK(!queue.tryPush(3));
	CHECK_EQ(queue.size(), size_t(2));
	CHECK_EQ(queue.amount(), size_t(2));
}

TEST(optionalQueue, pop) {
	Queue<int> queue;
	CHECK_EQ(queue.pop(), optional<int>());
	queue.push(5);
	CHECK_EQ(queue.pop(), optional<int>(5));
	CHECK_EQ(queue.pop(), optional<int>());
}

TEST(optionalQueue, peek) {
	Queue<int> queue;
	CHECK_EQ(queue.peek(), optional<int>());
	queue.push(5);
	queue.push(6);
	CHECK_EQ(queue.peek(), optional<int>(5));
	CHECK_EQ(queue.peek(), optional<int>(5)); // peek does not consume
	CHECK_EQ(queue.size(), size_t(2));
}

TEST(optionalQueue, peek_copiesElement) {
	Queue<std::shared_ptr<int>> queue;
	queue.push(std::make_shared<int>(1));
	auto peeked = queue.peek();
	CHECK(peeked.has_value());
	CHECK_EQ(peeked->use_count(), long(2)); // the queue keeps its own copy
	auto popped = queue.pop();
	CHECK(popped.has_value());
	CHECK(*popped == *peeked);
}

TEST(optionalQueue, exchange) {
	Queue<int> queue;
	CHECK_EQ(queue.exchange(1), optional<int>());
	CHECK(queue.empty()); // nothing inserted on an empty queue
	queue.push(2);
	queue.push(3);
	CHECK_EQ(queue.exchange(4), optional<int>(2));
	CHECK_EQ(queue.pop(), optional<int>(4));
	CHECK_EQ(queue.pop(), optional<int>(3));
}
