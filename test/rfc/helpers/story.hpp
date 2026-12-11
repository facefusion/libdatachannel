/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Story test harness for the RFC conformance tests in test/rfc/
//
// Each story is written against the text of the RFC, not against the current behavior of the
// library: a story fails when the library does not do what the RFC requires.

#pragma once

#include "rtc/rtc.hpp"
#include "rtc/rtp.hpp"

#include "../../test.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#define STORY_HAVE_SOCKETS 1
#else
#define STORY_HAVE_SOCKETS 0
#endif

namespace story {

using namespace std::chrono_literals;
using std::string;
using std::vector;

class Failure : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

class Skip : public std::runtime_error {
public:
	using std::runtime_error::runtime_error;
};

class Story {
public:
	Story(string rfc, string title) : mRfc(std::move(rfc)), mTitle(std::move(title)) {
		std::cout << "[" << mRfc << "] " << mTitle << std::endl;
	}

	void given(const string &text) { step("Given", text); }
	void when(const string &text) { step("When", text); }
	void then(const string &text) { step("Then", text); }
	void and_(const string &text) { step("And", text); }

	// Fails the story with a message that cites the section of the RFC that is violated
	void expect(bool condition, const string &section, const string &requirement) const {
		if (!condition)
			throw Failure(mRfc + " " + section + ": " + requirement);
		std::cout << "    ok  " << section << ": " << requirement << std::endl;
	}

	const string &rfc() const { return mRfc; }

private:
	void step(const char *keyword, const string &text) {
		std::cout << "  " << keyword << " " << text << std::endl;
	}

	string mRfc;
	string mTitle;
};

// Marks a story that documents a known deviation of the library from the RFC. The story is
// skipped and the deviation is printed, unless RTC_RFC_STORIES_RUN_GAPS is set in the environment.
inline void knownGap(const Story &s, const string &whatIsOff) {
	if (!std::getenv("RTC_RFC_STORIES_RUN_GAPS"))
		throw Skip("known gap, " + s.rfc() + ": " + whatIsOff);
}

inline TestResult run(const string &rfc, const string &title, std::function<void(Story &)> body) {
	try {
		Story s(rfc, title);
		body(s);
		return TestResult(true);
	} catch (const Skip &e) {
		std::cout << "  Skipped: " << e.what() << std::endl;
		return TestResult(true);
	} catch (const std::exception &e) {
		return TestResult(false, e.what());
	}
}

inline bool waitFor(std::function<bool()> predicate,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(10000)) {
	auto deadline = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() >= deadline)
			return predicate();
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return true;
}

inline void requireSockets() {
#if !STORY_HAVE_SOCKETS
	throw Skip("raw sockets are not available on this platform");
#endif
}

} // namespace story
