/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/http.hpp"

#include <list>
#include <memory>

using namespace rtc;
using namespace rtc::impl;

namespace {

// Copy into an exactly-sized heap buffer so that ASan catches any read past the end
std::unique_ptr<byte[]> buffer(const string &text) {
	auto data = std::make_unique<byte[]>(text.size() > 0 ? text.size() : 1);
	for (size_t i = 0; i < text.size(); ++i)
		data[i] = byte(text[i]);
	return data;
}

bool isRequest(const string &text) { return isHttpRequest(buffer(text).get(), text.size()); }

size_t parseLines(const string &text, std::list<string> &lines) {
	return parseHttpLines(buffer(text).get(), text.size(), lines);
}

using Lines = std::list<string>;

} // namespace

TEST(http, isHttpRequest) {
	CHECK(isRequest("GET / HTTP/1.1\r\n"));
	CHECK(isRequest("POST /x HTTP/1.1\r\n"));
	CHECK(isRequest("OPTIONS * HTTP/1.1\r\n"));
	CHECK(isRequest("CONNECT a:443 HTTP/1.1\r\n"));
}

TEST(http, isHttpRequest_partial) {
	// A prefix of a valid method may still become a request
	CHECK(isRequest(""));
	CHECK(isRequest("G"));
	CHECK(isRequest("GET"));
	CHECK(isRequest("ABCDEFGH")); // 8 letters, no space yet
}

TEST(http, isHttpRequest_invalid) {
	CHECK(!isRequest(" GET / HTTP/1.1")); // leading space
	CHECK(!isRequest("get / HTTP/1.1"));  // lowercase
	CHECK(!isRequest("HTTP/1.1 101 Switching Protocols"));
	CHECK(!isRequest("ABCDEFGHI / HTTP/1.1")); // method longer than 8
	CHECK(!isRequest("\x16\x03\x01\x02\x00")); // TLS ClientHello
	CHECK(!isRequest(string("G\0T / HTTP/1.1", 14)));
	CHECK(!isRequest("\xC7\xC5\xD4 /")); // high bytes are not letters
	CHECK(!isRequest("\r\n"));
}

TEST(http, parseHttpLines) {
	Lines lines;
	const string message = "GET / HTTP/1.1\r\nHost: a\r\n\r\nbody";
	CHECK_EQ(parseLines(message, lines), message.size() - 4);
	CHECK_EQ(lines, (Lines{"GET / HTTP/1.1", "Host: a"}));
}

TEST(http, parseHttpLines_bareLf) {
	Lines lines;
	const string message = "A\nB\r\n\n";
	CHECK_EQ(parseLines(message, lines), message.size());
	CHECK_EQ(lines, (Lines{"A", "B"}));
}

TEST(http, parseHttpLines_incomplete) {
	Lines lines;
	CHECK_EQ(parseLines("", lines), size_t(0));
	CHECK_EQ(parseLines("GET / HTTP/1.1", lines), size_t(0));
	CHECK_EQ(parseLines("GET / HTTP/1.1\r\n", lines), size_t(0));
	CHECK_EQ(parseLines("GET / HTTP/1.1\r\nHost: a\r\n", lines), size_t(0));
	CHECK_EQ(parseLines("GET / HTTP/1.1\r\nHost: a\r\n\r", lines), size_t(0));
}

TEST(http, parseHttpLines_everyPrefix) {
	// Every strict prefix of a message is incomplete, the full message is complete
	const string message = "GET /chat HTTP/1.1\r\nHost: example.com\r\nUpgrade: websocket\r\n\r\n";
	Lines lines;
	for (size_t len = 0; len < message.size(); ++len)
		CHECK_EQ(parseLines(message.substr(0, len), lines), size_t(0));
	CHECK_EQ(parseLines(message, lines), message.size());
	CHECK_EQ(lines.size(), size_t(3));
}

TEST(http, parseHttpLines_emptyFirstLine) {
	Lines lines;
	CHECK_EQ(parseLines("\r\n", lines), size_t(2));
	CHECK(lines.empty());
	CHECK_EQ(parseLines("\n", lines), size_t(1));
	CHECK(lines.empty());
}

TEST(http, parseHttpLines_clearsOutput) {
	Lines lines = {"stale"};
	CHECK_EQ(parseLines("partial", lines), size_t(0));
	CHECK(lines.empty());
}

TEST(http, parseHttpLines_loneCarriageReturns) {
	Lines lines;
	const string message = "A\rB\r\r\n\r\n";
	CHECK_EQ(parseLines(message, lines), message.size());
	CHECK_EQ(lines, (Lines{"A\rB\r"})); // only the CR right before LF is stripped
}

TEST(http, parseHttpLines_binary) {
	Lines lines;
	const string message("\0\xFF\x80\r\n\r\n", 7);
	CHECK_EQ(parseLines(message, lines), size_t(7));
	CHECK_EQ(lines, (Lines{string("\0\xFF\x80", 3)}));
}

TEST(http, parseHttpLines_large) {
	Lines lines;
	string message = "GET / HTTP/1.1\r\n";
	for (int i = 0; i < 10000; ++i)
		message += "X-Header-" + std::to_string(i) + ": value\r\n";
	CHECK_EQ(parseLines(message, lines), size_t(0)); // still incomplete, no limit
	message += "\r\n";
	CHECK_EQ(parseLines(message, lines), message.size());
	CHECK_EQ(lines.size(), size_t(10001));
}

TEST(http, parseHttpHeaders) {
	auto headers = parseHttpHeaders({"Host: example.com", "Upgrade: websocket"});
	CHECK_EQ(headers.size(), size_t(2));
	CHECK_EQ(headers.find("host")->second, string("example.com"));
	CHECK_EQ(headers.find("UPGRADE")->second, string("websocket"));
}

TEST(http, parseHttpHeaders_empty) {
	CHECK(parseHttpHeaders({}).empty());
	auto headers = parseHttpHeaders({""});
	CHECK_EQ(headers.size(), size_t(1));
	CHECK_EQ(headers.begin()->first, string());
}

TEST(http, parseHttpHeaders_noColon) {
	auto headers = parseHttpHeaders({"NoColonHere"});
	CHECK_EQ(headers.size(), size_t(1));
	CHECK_EQ(headers.find("nocolonhere")->second, string());
}

TEST(http, parseHttpHeaders_spacing) {
	auto headers =
	    parseHttpHeaders({"A:value", "B:    spaced", "C:", "D: ", ":orphan", "E: a:b:c"});
	CHECK_EQ(headers.find("a")->second, string("value"));
	CHECK_EQ(headers.find("b")->second, string("spaced"));
	CHECK_EQ(headers.find("c")->second, string());
	CHECK_EQ(headers.find("d")->second, string());
	CHECK_EQ(headers.find("")->second, string("orphan"));
	CHECK_EQ(headers.find("e")->second, string("a:b:c")); // split at the first colon only
}

TEST(http, parseHttpHeaders_whitespaceKept) {
	// Current behavior: only leading spaces are skipped; tabs and trailing whitespace are kept and
	// whitespace before the colon is part of the name
	auto headers = parseHttpHeaders({"A:\tv", "B: v  ", "C : v"});
	CHECK_EQ(headers.find("a")->second, string("\tv"));
	CHECK_EQ(headers.find("b")->second, string("v  "));
	CHECK(headers.find("c") == headers.end());
	CHECK_EQ(headers.find("c ")->second, string("v"));
}

TEST(http, parseHttpHeaders_duplicates) {
	auto headers = parseHttpHeaders({"Host: first", "host: second", "HOST: third"});
	CHECK_EQ(headers.count("Host"), size_t(3));
	CHECK_EQ(headers.find("host")->second, string("first")); // insertion order kept
}

TEST(http, parseHttpHeaders_foldedLine) {
	// Obsolete line folding is not supported: the continuation is a separate pseudo-header
	auto headers = parseHttpHeaders({"X-Long: part1", " part2"});
	CHECK_EQ(headers.find("x-long")->second, string("part1"));
	CHECK_EQ(headers.count(" part2"), size_t(1));
}
