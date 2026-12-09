/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/sha.hpp"

#include <algorithm>

#if RTC_ENABLE_WEBSOCKET

using namespace rtc;
using namespace rtc::impl;

namespace {

string hex(const binary &data) {
	static const char *digits = "0123456789abcdef";
	string result;
	for (auto b : data) {
		result += digits[std::to_integer<int>(b) >> 4];
		result += digits[std::to_integer<int>(b) & 0x0F];
	}
	return result;
}

} // namespace

TEST(sha, Sha1) {
	// FIPS 180-1 test vector
	CHECK_EQ(hex(Sha1(string("abc"))), string("a9993e364706816aba3e25717850c26c9cd0d89d"));
}

TEST(sha, Sha1_emptyString) {
	CHECK_EQ(hex(Sha1(string())), string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
}

TEST(sha, Sha1_binaryMatchesString) {
	const string text = "The quick brown fox jumps over the lazy dog";
	binary data(text.size());
	std::transform(text.begin(), text.end(), data.begin(), [](char c) { return byte(c); });
	CHECK_EQ(hex(Sha1(data)), string("2fd4e1c67a2d28fced849ee1bb76e7391b93eb12"));
	CHECK_EQ(Sha1(data), Sha1(text));
}

TEST(sha, Sha1_emptyBinary) {
	CHECK_EQ(hex(Sha1(binary())), string("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
}

#endif
