/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/global.hpp"

#include "impl/internals.hpp"

#include "plog/Appenders/IAppender.h"

#include <chrono>
#include <future>
#include <mutex>
#include <sstream>

namespace rtc {
// Defined in src/global.cpp but not declared in any public header
void InitLogger(plog::Severity severity, plog::IAppender *appender);
} // namespace rtc

using namespace rtc;
using namespace std::chrono_literals;

namespace {

string str(LogLevel level) {
	std::ostringstream out;
	out << level;
	return out.str();
}

struct RecordingAppender final : plog::IAppender {
	std::mutex mutex;
	std::vector<string> lines;

	void write(const plog::Record &record) override {
		std::lock_guard lock(mutex);
		lines.emplace_back(record.getMessage());
	}

	bool contains(const string &needle) {
		std::lock_guard lock(mutex);
		for (const auto &line : lines)
			if (line.find(needle) != string::npos)
				return true;
		return false;
	}
};

bool cleanupAndWait() { return Cleanup().wait_for(10s) == std::future_status::ready; }

} // namespace

TEST(global, InitLogger) {
	std::vector<std::pair<LogLevel, string>> records;
	std::mutex mutex;
	InitLogger(LogLevel::Warning, [&](LogLevel level, string message) {
		std::lock_guard lock(mutex);
		records.emplace_back(level, std::move(message));
	});
	PLOG_WARNING << "unit-warning-marker";
	PLOG_INFO << "unit-info-marker"; // below the level
	InitLogger(LogLevel::None);      // restore (replaces the callback by none)

	std::lock_guard lock(mutex);
	bool warning = false, info = false;
	for (const auto &[level, message] : records) {
		if (message.find("unit-warning-marker") != string::npos) {
			warning = true;
			CHECK(level == LogLevel::Warning);
		}
		if (message.find("unit-info-marker") != string::npos)
			info = true;
	}
	CHECK(warning);
	CHECK(!info);
}

TEST(global, InitLogger_replaceCallback) {
	int first = 0, second = 0;
	InitLogger(LogLevel::Error, [&](LogLevel, string) { ++first; });
	InitLogger(LogLevel::Error, [&](LogLevel, string) { ++second; });
	PLOG_ERROR << "unit-error-marker";
	InitLogger(LogLevel::None);
	CHECK_EQ(first, 0);
	CHECK_EQ(second, 1);
}

TEST(global, InitLogger_plogAppender) {
	static RecordingAppender appender; // stays registered with the logger
	InitLogger(plog::debug, &appender);
	PLOG_DEBUG << "unit-debug-marker";
	PLOG_VERBOSE << "unit-verbose-marker";
	InitLogger(LogLevel::None);
	CHECK(appender.contains("unit-debug-marker"));
	CHECK(!appender.contains("unit-verbose-marker"));
}

TEST(global, SetThreadPoolSize) {
	// Only takes effect at the next initialization
	CHECK(cleanupAndWait());
	SetThreadPoolSize(1); // clamped to the minimum of 2 threads
	CHECK(Preload());
	CHECK(cleanupAndWait());
	SetThreadPoolSize(0); // back to the default (hardware concurrency)
}

TEST(global, SetSctpSettings) {
	SctpSettings settings;
	settings.recvBufferSize = 1024 * 1024;
	settings.sendBufferSize = 1024 * 1024;
	settings.maxChunksOnQueue = 1000;
	settings.initialCongestionWindow = 10;
	settings.maxBurst = 5;
	settings.congestionControlModule = 0;
	settings.delayedSackTime = 20ms;
	settings.minRetransmitTimeout = 200ms;
	settings.maxRetransmitTimeout = 5s;
	settings.initialRetransmitTimeout = 1s;
	settings.maxRetransmitAttempts = 5;
	settings.heartbeatInterval = 10s;

	CHECK(cleanupAndWait());
	CHECK_NOTHROW(SetSctpSettings(settings)); // not initialized: stored for later
	CHECK(Preload());
	CHECK_NOTHROW(SetSctpSettings(settings)); // initialized: applied now
	CHECK_NOTHROW(SetSctpSettings({}));       // restore defaults
	CHECK(cleanupAndWait());
}

TEST(global, Preload) {
	CHECK(cleanupAndWait());
	CHECK(Preload());
	CHECK(!Preload()); // already preloaded
	CHECK(cleanupAndWait());
}

TEST(global, Cleanup) {
	CHECK(Preload() || true);
	auto future = Cleanup();
	CHECK(future.wait_for(10s) == std::future_status::ready);
	CHECK_NOTHROW(future.get());
	// A second cleanup without initialization is immediately ready
	CHECK(Cleanup().wait_for(0s) == std::future_status::ready);
}

TEST(global, operator_shl) {
	CHECK_EQ(str(LogLevel::Fatal), string("fatal"));
	CHECK_EQ(str(LogLevel::Error), string("error"));
	CHECK_EQ(str(LogLevel::Warning), string("warning"));
	CHECK_EQ(str(LogLevel::Info), string("info"));
	CHECK_EQ(str(LogLevel::Debug), string("debug"));
	CHECK_EQ(str(LogLevel::Verbose), string("verbose"));
	CHECK_EQ(str(LogLevel::None), string("none"));
	CHECK_EQ(str(static_cast<LogLevel>(42)), string("none"));
}
