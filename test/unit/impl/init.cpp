/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/init.hpp"
#include "impl/internals.hpp"
#include "impl/threadpool.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

bool ready(const std::shared_future<void> &future) {
	return future.wait_for(5s) == std::future_status::ready;
}

// Start from a cleaned-up state
bool cleanState() {
	return ready(Init::Instance().cleanup()) && ThreadPool::Instance().count() == 0;
}

int expectedPoolSize(unsigned int requested) {
	unsigned int count = requested > 0 ? requested : std::thread::hardware_concurrency();
	return int(std::max(count, MIN_THREADPOOL_SIZE));
}

} // namespace

TEST(Init, Instance) { CHECK(&Init::Instance() == &Init::Instance()); }

TEST(Init, constructor) {
	// The constructor (private) makes the cleanup future ready before any initialization
	CHECK(cleanState());
	auto future = Init::Instance().cleanup();
	CHECK(future.valid());
	CHECK(future.wait_for(0s) == std::future_status::ready);
	CHECK_NOTHROW(future.get());
}

TEST(Init, destructor) {
	// The singleton is intentionally leaked: the destructor never runs, the instance stays valid
	// for detached cleanup threads
	CHECK(cleanState());
	Init *instance = &Init::Instance();
	{
		auto token = instance->token();
	}
	CHECK(ready(instance->cleanup()));
	CHECK(instance == &Init::Instance());
}

TEST(Init, token) {
	CHECK(cleanState());
	{
		auto token = Init::Instance().token();
		CHECK(token != nullptr);
		CHECK(Init::Instance().token() == token); // shared while alive
		CHECK_EQ(ThreadPool::Instance().count(), expectedPoolSize(0));
	}
	// The global instance keeps the initialization alive until cleanup()
	CHECK_GT(ThreadPool::Instance().count(), 0);
	CHECK(ready(Init::Instance().cleanup()));
	CHECK_EQ(ThreadPool::Instance().count(), 0);
}

TEST(Init, token_outlivesCleanup) {
	CHECK(cleanState());
	auto token = Init::Instance().token();
	auto future = Init::Instance().cleanup();
	// The token keeps the library initialized
	CHECK(future.wait_for(20ms) == std::future_status::timeout);
	CHECK_GT(ThreadPool::Instance().count(), 0);
	CHECK(Init::Instance().token() == token);
	token.reset(); // last reference: cleanup happens without another cleanup() call
	CHECK(ready(future));
	CHECK_EQ(ThreadPool::Instance().count(), 0);
}

TEST(Init, token_concurrent) {
	CHECK(cleanState());
	std::vector<init_token> tokens(8);
	std::vector<std::thread> threads;
	for (size_t i = 0; i < tokens.size(); ++i)
		threads.emplace_back([&tokens, i]() { tokens[i] = Init::Instance().token(); });
	for (auto &t : threads)
		t.join();
	for (const auto &token : tokens)
		CHECK(token == tokens[0]);
	CHECK_EQ(ThreadPool::Instance().count(), expectedPoolSize(0));
	tokens.clear();
	CHECK(cleanState());
}

TEST(Init, preload) {
	CHECK(cleanState());
	CHECK(Init::Instance().preload());
	CHECK(!Init::Instance().preload()); // already preloaded
	CHECK_GT(ThreadPool::Instance().count(), 0);
	auto token = Init::Instance().token(); // reuses the preloaded instance
	CHECK(token != nullptr);
	token.reset();
	CHECK_GT(ThreadPool::Instance().count(), 0);
	CHECK(cleanState());
}

TEST(Init, cleanup) {
	CHECK(cleanState());
	// Cleanup without initialization is a no-op
	CHECK(ready(Init::Instance().cleanup()));
	CHECK(ready(Init::Instance().cleanup()));
}

TEST(Init, cleanup_repeatedCycles) {
	CHECK(cleanState());
	for (int i = 0; i < 5; ++i) {
		CHECK(Init::Instance().preload());
		CHECK_EQ(ThreadPool::Instance().count(), expectedPoolSize(0));
		auto future = ThreadPool::Instance().enqueue([i]() { return i; });
		CHECK_EQ(future.get(), i);
		CHECK(ready(Init::Instance().cleanup()));
		CHECK_EQ(ThreadPool::Instance().count(), 0);
	}
}

TEST(Init, cleanup_immediateReinit) {
	// Re-initializing while the previous cleanup may still be in flight must leave a working pool
	CHECK(cleanState());
	for (int i = 0; i < 5; ++i) {
		{
			auto token = Init::Instance().token();
		}
		Init::Instance().cleanup(); // do not wait
		auto token = Init::Instance().token();
		CHECK_EQ(ThreadPool::Instance().enqueue([]() { return 1; }).wait_for(5s),
		         std::future_status::ready);
	}
	CHECK(cleanState());
}

TEST(Init, setThreadPoolSize) {
	CHECK(cleanState());
	Init::Instance().setThreadPoolSize(5);
	{
		auto token = Init::Instance().token();
		CHECK_EQ(ThreadPool::Instance().count(), 5);
	}
	CHECK(cleanState());

	Init::Instance().setThreadPoolSize(1); // clamped to the minimum
	{
		auto token = Init::Instance().token();
		CHECK_EQ(ThreadPool::Instance().count(), int(MIN_THREADPOOL_SIZE));
	}
	CHECK(cleanState());

	Init::Instance().setThreadPoolSize(0); // back to the hardware concurrency default
	{
		auto token = Init::Instance().token();
		CHECK_EQ(ThreadPool::Instance().count(), expectedPoolSize(0));
	}
	CHECK(cleanState());
}

TEST(Init, setSctpSettings) {
	CHECK(cleanState());
	SctpSettings settings;
	settings.recvBufferSize = 1024 * 1024;
	settings.maxChunksOnQueue = 1000;
	Init::Instance().setSctpSettings(settings); // stored for the next init
	{
		auto token = Init::Instance().token();
		CHECK(token != nullptr);
		Init::Instance().setSctpSettings(settings); // applied immediately while initialized
		Init::Instance().setSctpSettings({});
	}
	CHECK(cleanState());
}

TEST(Init, doInit) {
	// doInit() (private) runs once per initialization, even with many tokens
	CHECK(cleanState());
	auto first = Init::Instance().token();
	const int count = ThreadPool::Instance().count();
	auto second = Init::Instance().token();
	CHECK(Init::Instance().preload() == false);
	CHECK_EQ(ThreadPool::Instance().count(), count);
	first.reset();
	second.reset();
	CHECK(cleanState());
}

TEST(Init, doCleanup) {
	// doCleanup() (private) runs on a detached thread and joins the worker threads
	CHECK(cleanState());
	CHECK(Init::Instance().preload());
	std::atomic<bool> started = false;
	std::atomic<bool> ran = false;
	ThreadPool::Instance().enqueue([&]() {
		started = true;
		std::this_thread::sleep_for(20ms);
		ran = true;
	});
	while (!started)
		std::this_thread::yield();
	CHECK(ready(Init::Instance().cleanup()));
	CHECK(ran); // busy workers are waited for
	CHECK_EQ(ThreadPool::Instance().count(), 0);
}
