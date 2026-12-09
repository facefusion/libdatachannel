/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/init.hpp"
#include "impl/threadpool.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <set>
#include <thread>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

// Release the global initialization so that the pool has no workers and tasks only run when the
// test calls runOne() itself
bool withoutWorkers() {
	if (Init::Instance().cleanup().wait_for(5s) != std::future_status::ready)
		return false;
	return ThreadPool::Instance().count() == 0;
}

} // namespace

TEST(ThreadPool, Instance) { CHECK(&ThreadPool::Instance() == &ThreadPool::Instance()); }

TEST(ThreadPool, constructor) {
	// The constructor is private, the singleton starts without workers
	CHECK(withoutWorkers());
	CHECK_EQ(ThreadPool::Instance().count(), 0);
}

TEST(ThreadPool, destructor) {
	// The singleton is intentionally leaked, so the destructor never runs: the instance must stay
	// usable after a full init/cleanup cycle
	{
		auto token = Init::Instance().token();
		CHECK_GT(ThreadPool::Instance().count(), 0);
	}
	CHECK(withoutWorkers());
	auto future = ThreadPool::Instance().enqueue([]() { return 1; });
	CHECK(ThreadPool::Instance().runOne());
	CHECK_EQ(future.get(), 1);
}

TEST(ThreadPool, count) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	pool.spawn(3);
	CHECK_EQ(pool.count(), 3);
	pool.join();
	CHECK_EQ(pool.count(), 0);
}

TEST(ThreadPool, spawn) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	pool.spawn(2);
	pool.spawn(); // default is one
	pool.spawn(0);
	pool.spawn(-1);
	CHECK_EQ(pool.count(), 3);

	std::vector<std::future<std::thread::id>> futures;
	for (int i = 0; i < 64; ++i)
		futures.push_back(pool.enqueue([]() {
			std::this_thread::sleep_for(1ms);
			return std::this_thread::get_id();
		}));
	std::set<std::thread::id> ids;
	for (auto &f : futures)
		ids.insert(f.get());
	CHECK(ids.count(std::this_thread::get_id()) == 0);
	CHECK_GE(ids.size(), size_t(1));
	CHECK_LE(ids.size(), size_t(3));
	pool.join();
}

TEST(ThreadPool, join) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	pool.join(); // no workers: returns immediately

	pool.spawn(2);
	std::atomic<int> done = 0;
	std::vector<std::future<void>> futures;
	for (int i = 0; i < 8; ++i)
		futures.push_back(pool.enqueue([&]() {
			std::this_thread::sleep_for(2ms);
			++done;
		}));
	for (auto &f : futures)
		f.wait();
	pool.join();
	CHECK_EQ(done.load(), 8);
	CHECK_EQ(pool.count(), 0);

	// Joined pools can be spawned again
	pool.spawn(1);
	CHECK_EQ(pool.enqueue([]() { return 7; }).get(), 7);
	pool.join();
}

TEST(ThreadPool, clear) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	bool ran = false;
	auto future = pool.enqueue([&]() { ran = true; });
	pool.clear();
	// The task is dropped without running: its promise is broken
	CHECK_THROWS_AS(future.get(), std::future_error);
	CHECK(!ran);
}

TEST(ThreadPool, run) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	pool.spawn(1); // the worker executes run()
	auto name = pool.enqueue([]() {
		char buffer[16] = {};
		pthread_getname_np(pthread_self(), buffer, sizeof(buffer));
		return string(buffer);
	});
	CHECK_EQ(name.get(), string("RTC worker"));
	pool.join();
}

TEST(ThreadPool, runOne) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	auto future = pool.enqueue([](int a, int b) { return a * b; }, 6, 7);
	CHECK(future.wait_for(0s) == std::future_status::timeout);
	CHECK(pool.runOne());
	CHECK_EQ(future.get(), 42);
}

TEST(ThreadPool, runOne_exception) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	auto future = pool.enqueue([]() -> int { throw std::runtime_error("task failed"); });
	CHECK(pool.runOne()); // the exception is captured in the future
	CHECK_THROWS_AS(future.get(), std::runtime_error);
}

TEST(ThreadPool, runOne_scheduleOrder) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	std::vector<int> order;
	const auto now = ThreadPool::clock::now();
	pool.schedule(now + 3ms, [&]() { order.push_back(3); });
	pool.schedule(now + 1ms, [&]() { order.push_back(1); });
	pool.schedule(now + 2ms, [&]() { order.push_back(2); });
	pool.enqueue([&]() { order.push_back(0); });
	for (int i = 0; i < 4; ++i)
		CHECK(pool.runOne());
	CHECK_EQ(order, (std::vector<int>{0, 1, 2, 3}));
}

TEST(ThreadPool, runOne_delayedTask) {
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	const auto start = ThreadPool::clock::now();
	auto future = pool.schedule(20ms, []() { return ThreadPool::clock::now(); });
	CHECK(pool.runOne()); // waits for the task to be due
	CHECK_GE(future.get() - start, ThreadPool::clock::duration(20ms));
}

TEST(threadpool, void_dequeue) {
	// dequeue() (private) returns a null function when joining: a worker exits its loop
	CHECK(withoutWorkers());
	auto &pool = ThreadPool::Instance();
	pool.spawn(1);
	auto delayed = pool.schedule(1h, []() {}); // pending task must not keep the worker alive
	const auto start = std::chrono::steady_clock::now();
	pool.join();
	CHECK_LT(std::chrono::steady_clock::now() - start, std::chrono::steady_clock::duration(2s));
	pool.clear();
	CHECK_THROWS_AS(delayed.get(), std::future_error);
}
