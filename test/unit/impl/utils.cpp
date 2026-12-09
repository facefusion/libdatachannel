/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <set>
#include <thread>

#if defined(__linux__)
#include <sys/prctl.h>
#endif

using namespace rtc;
using namespace rtc::impl;

namespace {

binary bytes(const string &text) {
	binary data(text.size());
	std::transform(text.begin(), text.end(), data.begin(), [](char c) { return byte(c); });
	return data;
}

uint64_t ntp_now() {
	const double secs =
	    std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
	return uint64_t((secs + 2208988800.) * double(uint64_t(1) << 32));
}

#if defined(__linux__)
string current_thread_name() {
	char name[17] = {};
	prctl(PR_GET_NAME, name);
	return name;
}
#endif

} // namespace

TEST(utils, explode) {
	CHECK_EQ(utils::explode("a,b,c", ','), (std::vector<string>{"a", "b", "c"}));
}

TEST(utils, explode_emptyString) { CHECK(utils::explode("", ',').empty()); }

TEST(utils, explode_noDelimiter) {
	CHECK_EQ(utils::explode("abc", ','), (std::vector<string>{"abc"}));
}

TEST(utils, explode_emptyTokens) {
	// getline semantics: inner and leading empty tokens are kept, a trailing one is dropped
	CHECK_EQ(utils::explode(",a,,b,", ','), (std::vector<string>{"", "a", "", "b"}));
	CHECK_EQ(utils::explode(",", ','), (std::vector<string>{""}));
}

TEST(utils, explode_embeddedNul) {
	const string text("a\0b,c", 5);
	CHECK_EQ(utils::explode(text, ','), (std::vector<string>{string("a\0b", 3), "c"}));
}

TEST(utils, implode) { CHECK_EQ(utils::implode({"a", "b", "c"}, ','), string("a,b,c")); }

TEST(utils, implode_empty) {
	CHECK_EQ(utils::implode({}, ','), string());
	CHECK_EQ(utils::implode({""}, ','), string());
	CHECK_EQ(utils::implode({"", ""}, ','), string(","));
}

TEST(utils, implode_single) { CHECK_EQ(utils::implode({"abc"}, ';'), string("abc")); }

TEST(utils, implode_roundTrip) {
	const std::vector<string> tokens = {"chat", "superchat", "", "x"};
	CHECK_EQ(utils::explode(utils::implode(tokens, ','), ','), tokens);
}

TEST(utils, url_decode) {
	CHECK_EQ(utils::url_decode("user%40example.com"), string("user@example.com"));
	CHECK_EQ(utils::url_decode("a%2Fb%2fc"), string("a/b/c"));
	CHECK_EQ(utils::url_decode("plain"), string("plain"));
	CHECK_EQ(utils::url_decode(""), string());
}

TEST(utils, url_decode_plusIsKept) {
	// RFC 3986 percent-decoding does not map '+' to space
	CHECK_EQ(utils::url_decode("a+b"), string("a+b"));
}

TEST(utils, url_decode_allBytes) {
	static const char *digits = "0123456789ABCDEF";
	string encoded;
	for (int i = 0; i < 256; ++i) {
		encoded += '%';
		encoded += digits[i >> 4];
		encoded += digits[i & 0x0F];
	}
	const string decoded = utils::url_decode(encoded);
	CHECK_EQ(decoded.size(), size_t(256));
	for (int i = 0; i < 256; ++i)
		CHECK_EQ(static_cast<unsigned char>(decoded[i]), static_cast<unsigned char>(i));
}

TEST(utils, url_decode_nulByte) { CHECK_EQ(utils::url_decode("a%00b"), string("a\0b", 3)); }

TEST(utils, url_decode_truncatedEscape) {
	// Invalid escapes are kept verbatim
	CHECK_EQ(utils::url_decode("%"), string("%"));
	CHECK_EQ(utils::url_decode("abc%"), string("abc%"));
	CHECK_EQ(utils::url_decode("abc%4"), string("abc%4"));
}

TEST(utils, url_decode_invalidHex) {
	CHECK_EQ(utils::url_decode("%zz"), string("%zz"));
	CHECK_EQ(utils::url_decode("%4g"), string("%4g"));
	CHECK_EQ(utils::url_decode("%g4"), string("%g4"));
	// std::stoi would accept a sign or whitespace, isxdigit must reject them first
	CHECK_EQ(utils::url_decode("%+1"), string("%+1"));
	CHECK_EQ(utils::url_decode("%-1"), string("%-1"));
	CHECK_EQ(utils::url_decode("% 1"), string("% 1"));
}

TEST(utils, url_decode_noDoubleDecoding) {
	CHECK_EQ(utils::url_decode("%2541"), string("%41"));
	CHECK_EQ(utils::url_decode("%%41"), string("%A"));
}

TEST(utils, url_decode_highBytes) {
	// Non-ASCII input bytes, including after '%', must not trip the decoder
	const string text = "\xC3\xA9%\xC3\xA9%\xFF\xFF";
	CHECK_EQ(utils::url_decode(text), text);
}

TEST(utils, base64_encode) {
	// RFC 4648 section 10 test vectors
	CHECK_EQ(utils::base64_encode(bytes("")), string(""));
	CHECK_EQ(utils::base64_encode(bytes("f")), string("Zg=="));
	CHECK_EQ(utils::base64_encode(bytes("fo")), string("Zm8="));
	CHECK_EQ(utils::base64_encode(bytes("foo")), string("Zm9v"));
	CHECK_EQ(utils::base64_encode(bytes("foob")), string("Zm9vYg=="));
	CHECK_EQ(utils::base64_encode(bytes("fooba")), string("Zm9vYmE="));
	CHECK_EQ(utils::base64_encode(bytes("foobar")), string("Zm9vYmFy"));
}

TEST(utils, base64_encode_alphabetEdges) {
	CHECK_EQ(utils::base64_encode(binary{byte(0xFB), byte(0xFF), byte(0xBF)}), string("+/+/"));
	CHECK_EQ(utils::base64_encode(binary{byte(0xFF)}), string("/w=="));
	CHECK_EQ(utils::base64_encode(binary{byte(0xFF), byte(0xFF)}), string("//8="));
	CHECK_EQ(utils::base64_encode(binary{byte(0), byte(0), byte(0)}), string("AAAA"));
}

TEST(utils, base64_encode_lengths) {
	for (size_t n = 0; n < 64; ++n) {
		binary data(n, byte(0xA5));
		const string out = utils::base64_encode(data);
		CHECK_EQ(out.size(), 4 * ((n + 2) / 3));
		CHECK(std::all_of(out.begin(), out.end(), [](char c) {
			return std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '/' || c == '=';
		}));
	}
}

TEST(utils, base64_encode_large) {
	binary data(3 * 100000 + 1, byte(0));
	const string out = utils::base64_encode(data);
	CHECK_EQ(out.size(), size_t(4 * 100001));
	CHECK_EQ(out.substr(out.size() - 4), string("AA=="));
}

TEST(utils, random_seed) {
	auto seed = utils::random_seed();
	CHECK_GE(seed.size(), size_t(2));
	std::vector<uint32_t> values(8);
	seed.generate(values.begin(), values.end());
	auto other = utils::random_seed();
	std::vector<uint32_t> otherValues(8);
	other.generate(otherValues.begin(), otherValues.end());
	CHECK_NE(values, otherValues);
}

TEST(utils, random_seed_engine) {
	auto engine = utils::random_engine();
	std::set<uint32_t> values;
	for (int i = 0; i < 100; ++i)
		values.insert(engine());
	CHECK_GT(values.size(), size_t(90));

	auto bytesEngine = utils::random_bytes_engine();
	std::set<uint8_t> byteValues;
	for (int i = 0; i < 4096; ++i)
		byteValues.insert(bytesEngine());
	CHECK_GT(byteValues.size(), size_t(200));
}

TEST(utils, random_seed_toUint) {
	CHECK_EQ(utils::to_uint16(0), uint16_t(0));
	CHECK_EQ(utils::to_uint16(65535), uint16_t(65535));
	CHECK_THROWS_AS(utils::to_uint16(65536), std::invalid_argument);
	CHECK_THROWS_AS(utils::to_uint16(-1), std::invalid_argument);
	CHECK_EQ(utils::to_uint32(int64_t(4294967295)), uint32_t(4294967295u));
	CHECK_THROWS_AS(utils::to_uint32(int64_t(4294967296)), std::invalid_argument);
	CHECK_THROWS_AS(utils::to_uint32(-1), std::invalid_argument);
}

TEST(utils, ntp_time) {
	const uint64_t before = ntp_now();
	const uint64_t value = utils::ntp_time();
	const uint64_t after = ntp_now();
	// Allow a few microseconds of rounding slack (1 unit is ~233 ps)
	const uint64_t slack = uint64_t(1) << 20;
	CHECK_GE(value + slack, before);
	CHECK_LE(value, after + slack);
	// NTP seconds are after 2020-01-01 (3786825600) and fit 32 bits until 2036
	CHECK_GT(value >> 32, uint64_t(3786825600u));
}

TEST(utils, set_name) {
	string observed;
	std::thread t([&]() {
		utils::this_thread::set_name("unit-test-name");
#if defined(__linux__)
		observed = current_thread_name();
#endif
	});
	t.join();
#if defined(__linux__)
	CHECK_EQ(observed, string("unit-test-name"));
#endif
}

TEST(utils, set_name_truncated) {
	string observed;
	std::thread t([&]() {
		utils::this_thread::set_name("a-very-long-thread-name-exceeding-limits");
		utils::this_thread::set_name("");
#if defined(__linux__)
		observed = current_thread_name();
#endif
	});
	t.join();
#if defined(__linux__)
	CHECK_EQ(observed, string());
#endif
}
