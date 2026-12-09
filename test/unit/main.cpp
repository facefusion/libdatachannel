/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Unit test runner.
 *
 *   unit-tests                 run every test
 *   unit-tests Rtp Sha.compute run the tests whose "Suite.name" starts with any argument
 *   unit-tests --list          list the tests without running them
 */

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>

using namespace std::chrono;

namespace {

bool selected(const unit::Case &test, const std::vector<std::string> &filters) {
	if (filters.empty())
		return true;

	const std::string id = test.suite + "." + test.name;
	return std::any_of(filters.begin(), filters.end(),
	                   [&](const std::string &filter) { return id.rfind(filter, 0) == 0; });
}

} // namespace

int main(int argc, char **argv) {
	bool list = false;
	std::vector<std::string> filters;
	for (int i = 1; i < argc; ++i) {
		std::string arg = argv[i];
		if (arg == "--list")
			list = true;
		else
			filters.push_back(arg);
	}

	auto &cases = unit::registry();
	std::stable_sort(cases.begin(), cases.end(),
	                 [](const unit::Case &a, const unit::Case &b) { return a.suite < b.suite; });

	if (list) {
		for (const auto &test : cases)
			if (selected(test, filters))
				std::cout << test.suite << "." << test.name << std::endl;
		return 0;
	}

	// RTC_TEST_LOG=1..6 shows the library's log (Fatal to Verbose) for debugging a test
	const char *logLevel = std::getenv("RTC_TEST_LOG");
	rtc::InitLogger(logLevel ? static_cast<rtc::LogLevel>(std::atoi(logLevel)) : rtc::LogLevel::None);

	int passed = 0;
	std::vector<std::string> failures;
	const auto start = steady_clock::now();
	for (const auto &test : cases) {
		if (!selected(test, filters))
			continue;

		const std::string id = test.suite + "." + test.name;
		const auto testStart = steady_clock::now();
		std::string error;
		try {
			test.function();
		} catch (const unit::Failure &e) {
			error = e.what();
		} catch (const std::exception &e) {
			error =
			    test.file + ":" + std::to_string(test.line) + ": uncaught exception: " + e.what();
		} catch (...) {
			error =
			    test.file + ":" + std::to_string(test.line) + ": uncaught non-standard exception";
		}
		const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - testStart).count();

		if (error.empty()) {
			++passed;
			std::cout << "[ PASS ] " << id << " (" << elapsed << " ms)" << std::endl;
		} else {
			failures.push_back(id + "\n         " + error);
			std::cout << "[ FAIL ] " << id << "\n         " << error << std::endl;
		}
	}

	const auto total = duration_cast<milliseconds>(steady_clock::now() - start).count();
	std::cout << std::endl
	          << passed + failures.size() << " tests in " << total << " ms, " << passed
	          << " passed, " << failures.size() << " failed" << std::endl;

	for (const auto &failure : failures)
		std::cout << "[ FAIL ] " << failure << std::endl;

	rtc::Cleanup();
	return failures.empty() ? 0 : 1;
}
