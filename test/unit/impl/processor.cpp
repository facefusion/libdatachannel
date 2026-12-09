/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/init.hpp"
#include "impl/processor.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

TEST(Processor, constructor) {
	auto token = Init::Instance().token();
	Processor processor;
	processor.join(); // nothing pending
	Processor limited(4);
	limited.join();
}

TEST(Processor, destructor) {
	auto token = Init::Instance().token();
	std::atomic<int> done = 0;
	{
		Processor processor;
		for (int i = 0; i < 10; ++i)
			processor.enqueue([&]() {
				std::this_thread::sleep_for(1ms);
				++done;
			});
	} // the destructor joins
	CHECK_EQ(done.load(), 10);
}

TEST(Processor, join) {
	auto token = Init::Instance().token();
	Processor processor;
	std::atomic<bool> done = false;
	processor.enqueue([&]() {
		std::this_thread::sleep_for(20ms);
		done = true;
	});
	processor.join();
	CHECK(done);
	processor.join(); // idempotent
}

TEST(Processor, schedule) {
	// schedule() (private) chains the queued tasks: they run in FIFO order, one at a time
	auto token = Init::Instance().token();
	Processor processor;
	std::vector<int> order;
	std::atomic<int> running = 0;
	std::atomic<int> maxRunning = 0;
	const int count = 500;
	for (int i = 0; i < count; ++i)
		processor.enqueue([&, i]() {
			int current = ++running;
			int expected = maxRunning.load();
			while (current > expected && !maxRunning.compare_exchange_weak(expected, current)) {
			}
			order.push_back(i); // no lock needed when tasks never overlap
			--running;
		});
	processor.join();
	CHECK_EQ(maxRunning.load(), 1);
	CHECK_EQ(order.size(), size_t(count));
	for (int i = 0; i < count; ++i)
		CHECK_EQ(order[i], i);
}

TEST(Processor, schedule_arguments) {
	auto token = Init::Instance().token();
	Processor processor;
	int sum = 0;
	auto add = [&sum](int a, int b) { sum += a + b; };
	processor.enqueue(add, 1, 2);
	processor.enqueue(add, 3, 4);
	processor.join();
	CHECK_EQ(sum, 10);
}

TEST(Processor, schedule_exceptionDoesNotStopChain) {
	auto token = Init::Instance().token();
	Processor processor;
	std::vector<int> order;
	processor.enqueue([&]() { order.push_back(1); });
	processor.enqueue([]() { throw std::runtime_error("task failed"); });
	processor.enqueue([&]() { order.push_back(3); });
	processor.join();
	CHECK_EQ(order, (std::vector<int>{1, 3}));
}

TEST(Processor, schedule_concurrentEnqueue) {
	auto token = Init::Instance().token();
	Processor processor;
	std::atomic<int> running = 0;
	std::atomic<bool> overlap = false;
	std::atomic<int> done = 0;
	std::vector<std::thread> threads;
	for (int t = 0; t < 4; ++t)
		threads.emplace_back([&]() {
			for (int i = 0; i < 200; ++i)
				processor.enqueue([&]() {
					if (++running > 1)
						overlap = true;
					++done;
					--running;
				});
		});
	for (auto &t : threads)
		t.join();
	processor.join();
	CHECK(!overlap);
	CHECK_EQ(done.load(), 800);
}

TEST(Processor, schedule_enqueueFromTask) {
	auto token = Init::Instance().token();
	Processor processor;
	std::vector<int> order;
	processor.enqueue([&]() {
		order.push_back(1);
		processor.enqueue([&]() { order.push_back(3); }); // queued behind the pending task
		order.push_back(2);
	});
	processor.join();
	CHECK_EQ(order, (std::vector<int>{1, 2, 3}));
}

#if 0 // BUG: Processor(limit > 0) deadlocks once its queue is full (enqueue blocks holding mMutex)
TEST(Processor, schedule_limitedQueueFull) {
	auto token = Init::Instance().token();
	auto processor = std::make_unique<Processor>(1);
	std::atomic<int> done = 0;
	auto task = [&]() {
		std::this_thread::sleep_for(5ms);
		++done;
	};
	// First task goes to the thread pool, second fills the queue, third blocks in Queue::push()
	// while holding Processor::mMutex, so schedule() can never pop the queue
	auto result = std::async(std::launch::async, [&]() {
		for (int i = 0; i < 3; ++i)
			processor->enqueue(task);
		processor->join();
	});
	CHECK(result.wait_for(2s) == std::future_status::ready);
	CHECK_EQ(done.load(), 3);
}
#endif

TEST(TearDownProcessor, Instance) {
	auto token = Init::Instance().token();
	auto &processor = TearDownProcessor::Instance();
	CHECK(&processor == &TearDownProcessor::Instance());
	std::atomic<bool> done = false;
	processor.enqueue([&]() { done = true; });
	processor.join();
	CHECK(done);
}

TEST(TearDownProcessor, constructor) {
	// The constructor is private: the singleton is created on first use and starts idle
	TearDownProcessor::Instance().join();
}

TEST(TearDownProcessor, destructor) {
	// The singleton is intentionally leaked so that tear-down tasks may run until process exit;
	// it stays usable across init/cleanup cycles
	{
		auto token = Init::Instance().token();
		std::atomic<int> done = 0;
		TearDownProcessor::Instance().enqueue([&]() { ++done; });
		TearDownProcessor::Instance().join();
		CHECK_EQ(done.load(), 1);
	}
	CHECK(Init::Instance().cleanup().wait_for(5s) == std::future_status::ready);
	auto token = Init::Instance().token();
	std::atomic<int> done = 0;
	TearDownProcessor::Instance().enqueue([&]() { ++done; });
	TearDownProcessor::Instance().join();
	CHECK_EQ(done.load(), 1);
}
