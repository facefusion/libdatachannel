/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/init.hpp"
#include "impl/logcounter.hpp"
#include "impl/threadpool.hpp"

#include "plog/Log.h"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

// Appender capturing the records written by a LogCounter (only records with our marker text)
struct CaptureAppender : plog::IAppender {
	void write(const plog::Record &record) override {
		std::lock_guard lock(mutex);
		string message = record.getMessage();
		if (message.find("unit-logcounter") != string::npos)
			messages.push_back(std::move(message));
	}

	std::vector<string> take() {
		std::lock_guard lock(mutex);
		return std::exchange(messages, {});
	}

	std::mutex mutex;
	std::vector<string> messages;
};

CaptureAppender &capture() {
	static auto *appender = []() {
		auto *a = new CaptureAppender;
		plog::get()->addAppender(a);
		return a;
	}();
	return *appender;
}

bool waitForMessages(size_t count, std::vector<string> &out) {
	const auto deadline = std::chrono::steady_clock::now() + 2s;
	while (std::chrono::steady_clock::now() < deadline) {
		auto taken = capture().take();
		out.insert(out.end(), taken.begin(), taken.end());
		if (out.size() >= count)
			return true;
		std::this_thread::sleep_for(1ms);
	}
	return false;
}

// Occupy every worker of the thread pool until release() is called
class PoolBlocker {
public:
	PoolBlocker() : mReleased(mPromise.get_future().share()) {
		const int count = ThreadPool::Instance().count();
		std::atomic<int> started = 0;
		for (int i = 0; i < count; ++i)
			mFutures.push_back(ThreadPool::Instance().enqueue([this, &started]() {
				++started;
				mReleased.wait();
			}));
		while (started < count)
			std::this_thread::yield();
	}
	~PoolBlocker() { release(); }

	void release() {
		if (!std::exchange(mDone, true))
			mPromise.set_value();
		for (auto &f : mFutures)
			f.wait();
	}

private:
	std::promise<void> mPromise;
	std::shared_future<void> mReleased;
	std::vector<std::future<void>> mFutures;
	bool mDone = false;
};

// plog::none passes the severity check even when logging is disabled, so the record is written
// to the appenders without changing the global log level
const plog::Severity severity = plog::none;

} // namespace

TEST(LogCounter, constructor) {
	auto token = Init::Instance().token();
	capture().take();
	{
		LogCounter counter(severity, "unit-logcounter constructor", 0s);
	}
	std::this_thread::sleep_for(10ms);
	CHECK(capture().take().empty()); // nothing is logged without increments
}

TEST(LogCounter, operator_inc) {
	auto token = Init::Instance().token();
	capture().take();
	LogCounter counter(severity, "unit-logcounter inc", 0s);
	counter++;
	std::vector<string> messages;
	CHECK(waitForMessages(1, messages));
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0].find("unit-logcounter inc: ") == 0);
	CHECK(messages[0].find("(over 0 seconds)") != string::npos);
}

TEST(LogCounter, operator_inc_aggregates) {
	auto token = Init::Instance().token();
	capture().take();
	PoolBlocker blocker; // keep the report pending while incrementing
	LogCounter counter(severity, "unit-logcounter aggregate", 0s);
	LogCounter copy = counter; // copies share the count
	for (int i = 0; i < 5; ++i)
		counter++;
	copy++;
	blocker.release();
	// Only the first increment schedules a report, which carries the total count
	std::vector<string> messages;
	CHECK(waitForMessages(1, messages));
	std::this_thread::sleep_for(10ms);
	auto extra = capture().take();
	messages.insert(messages.end(), extra.begin(), extra.end());
	CHECK_EQ(messages, (std::vector<string>{"unit-logcounter aggregate: 6 (over 0 seconds)"}));

	// The count is reset by the report, the next increment starts a new period
	counter++;
	messages.clear();
	CHECK(waitForMessages(1, messages));
	CHECK_EQ(messages, (std::vector<string>{"unit-logcounter aggregate: 1 (over 0 seconds)"}));
}

TEST(LogCounter, operator_inc_destroyedBeforeReport) {
	auto token = Init::Instance().token();
	capture().take();
	{
		PoolBlocker blocker;
		{
			LogCounter counter(severity, "unit-logcounter destroyed", 0s);
			counter++;
			counter++;
		}
	}
	// The report lambda takes a weak_ptr, but the scheduled task binds the shared_ptr itself, so
	// the data outlives the counter and the pending report is still written
	std::vector<string> messages;
	CHECK(waitForMessages(1, messages));
	CHECK_EQ(messages, (std::vector<string>{"unit-logcounter destroyed: 2 (over 0 seconds)"}));
}
