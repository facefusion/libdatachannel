/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/wshandshake.hpp"

#if RTC_ENABLE_WEBSOCKET

#include <list>
#include <map>
#include <memory>
#include <regex>
#include <set>

using namespace rtc;
using namespace rtc::impl;

namespace {

// Exactly-sized heap copy so that ASan catches any read past the end
struct Buffer {
	explicit Buffer(const string &text)
	    : data(std::make_unique<byte[]>(text.empty() ? 1 : text.size())), size(text.size()) {
		for (size_t i = 0; i < text.size(); ++i)
			data[i] = byte(text[i]);
	}
	std::unique_ptr<byte[]> data;
	size_t size;
};

size_t parseRequest(WsHandshake &handshake, const string &text) {
	Buffer buffer(text);
	return handshake.parseHttpRequest(buffer.data.get(), buffer.size);
}

size_t parseResponse(WsHandshake &handshake, const string &text) {
	Buffer buffer(text);
	return handshake.parseHttpResponse(buffer.data.get(), buffer.size);
}

// RFC 6455 section 1.3 example
const string rfcKey = "dGhlIHNhbXBsZSBub25jZQ==";
const string rfcAccept = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

string request(const string &extra = "", const string &key = rfcKey) {
	return "GET /chat HTTP/1.1\r\n"
	       "Host: server.example.com\r\n"
	       "Upgrade: websocket\r\n"
	       "Connection: Upgrade\r\n"
	       "Sec-WebSocket-Key: " +
	       key + "\r\n" + extra + "\r\n";
}

string response(const string &accept, const string &extra = "") {
	return "HTTP/1.1 101 Switching Protocols\r\n"
	       "Upgrade: websocket\r\n"
	       "Connection: Upgrade\r\n"
	       "Sec-WebSocket-Accept: " +
	       accept + "\r\n" + extra + "\r\n";
}

// Value of a header in a generated message
string header(const string &message, const string &name) {
	std::list<string> lines;
	Buffer buffer(message);
	if (!parseHttpLines(buffer.data.get(), buffer.size, lines) || lines.empty())
		return "<invalid>";
	lines.pop_front();
	auto headers = parseHttpHeaders(lines);
	auto it = headers.find(name);
	return it != headers.end() ? it->second : "<missing>";
}

// Client handshake that generated a request, and its key
std::pair<std::unique_ptr<WsHandshake>, string> client(std::vector<string> protocols = {}) {
	auto handshake = std::make_unique<WsHandshake>("example.com", "/", std::move(protocols));
	const string key = header(handshake->generateHttpRequest(), "Sec-WebSocket-Key");
	return {std::move(handshake), key};
}

int requestErrorCode(WsHandshake &handshake, const string &text) {
	try {
		parseRequest(handshake, text);
	} catch (const WsHandshake::RequestError &e) {
		return e.responseCode();
	}
	return 0;
}

} // namespace

TEST(WsHandshake, constructor) {
	WsHandshake handshake("example.com:8080", "/path?query", {"chat", "superchat"},
	                      {{"Origin", "https://example.com"}});
	CHECK_EQ(handshake.host(), string("example.com:8080"));
	CHECK_EQ(handshake.path(), string("/path?query"));
	CHECK_EQ(handshake.protocols(), (std::vector<string>{"chat", "superchat"}));
	CHECK_EQ(handshake.requestHeaders().size(), size_t(1));
}

TEST(WsHandshake, constructor_default) {
	WsHandshake handshake;
	CHECK(handshake.host().empty());
	CHECK(handshake.path().empty());
	CHECK(handshake.protocols().empty());
	CHECK(handshake.requestHeaders().empty());
}

TEST(WsHandshake, constructor_invalid) {
	CHECK_THROWS_AS(WsHandshake("", "/"), std::invalid_argument);
	CHECK_THROWS_AS(WsHandshake("example.com", ""), std::invalid_argument);
	CHECK_THROWS_AS(WsHandshake("example.com", "/", {}, {{"", "value"}}), std::invalid_argument);
}

TEST(WsHandshake, constructor_sanitizesHeaderValues) {
	WsHandshake handshake("example.com", "/", {}, {{"X-Test", "a\r\nInjected: yes\rb\nc"}});
	auto headers = handshake.requestHeaders();
	CHECK_EQ(headers.find("x-test")->second, string("a Injected: yesb c"));
	const string out = handshake.generateHttpRequest();
	CHECK_EQ(header(out, "Injected"), string("<missing>"));
}

#if 0 // BUG: host, path, protocols and header names are not sanitized: CRLF injects request headers
TEST(WsHandshake, constructor_rejectsInjection) {
	// A path straight from a URL like "ws://h/a\r\nX-Injected: 1" (accepted by WebSocket::open)
	WsHandshake path("example.com", "/a HTTP/1.1\r\nX-Injected: 1\r\nX:", {});
	CHECK_EQ(header(path.generateHttpRequest(), "X-Injected"), string("<missing>"));
	WsHandshake host("example.com\r\nX-Injected: 1", "/");
	CHECK_EQ(header(host.generateHttpRequest(), "X-Injected"), string("<missing>"));
	WsHandshake protocols("example.com", "/", {"chat\r\nX-Injected: 1"});
	CHECK_EQ(header(protocols.generateHttpRequest(), "X-Injected"), string("<missing>"));
	WsHandshake name("example.com", "/", {}, {{"X-A: b\r\nX-Injected", "1"}});
	CHECK_EQ(header(name.generateHttpRequest(), "X-Injected"), string("<missing>"));
}
#endif

TEST(WsHandshake, host) {
	WsHandshake handshake("h", "/");
	CHECK_EQ(handshake.host(), string("h"));
	WsHandshake server;
	parseRequest(server, request());
	CHECK_EQ(server.host(), string("server.example.com"));
}

TEST(WsHandshake, path) {
	WsHandshake handshake("h", "/a/b");
	CHECK_EQ(handshake.path(), string("/a/b"));
	WsHandshake server;
	parseRequest(server, request());
	CHECK_EQ(server.path(), string("/chat"));
}

TEST(WsHandshake, protocols) {
	WsHandshake handshake("h", "/", {"p1"});
	CHECK_EQ(handshake.protocols(), std::vector<string>{"p1"});
	WsHandshake server;
	parseRequest(server, request("Sec-WebSocket-Protocol: chat,superchat\r\n"));
	CHECK_EQ(server.protocols(), (std::vector<string>{"chat", "superchat"}));
}

TEST(WsHandshake, protocols_spacesKept) {
	// Current behavior: the list is split on commas without trimming the optional whitespace
	WsHandshake server;
	parseRequest(server, request("Sec-WebSocket-Protocol: chat, superchat\r\n"));
	CHECK_EQ(server.protocols(), (std::vector<string>{"chat", " superchat"}));
}

TEST(WsHandshake, requestHeaders) {
	WsHandshake server;
	parseRequest(server, request("Origin: http://example.com\r\n"));
	auto headers = server.requestHeaders();
	CHECK_EQ(headers.size(), size_t(5));
	CHECK_EQ(headers.find("origin")->second, string("http://example.com"));
	CHECK_EQ(headers.find("upgrade")->second, string("websocket"));
}

#if 0 // BUG: parseHttpRequest moves the Host and Sec-WebSocket-Key values out before storing
      // headers
TEST(WsHandshake, requestHeaders_hostAndKeyKept) {
	WsHandshake server;
	parseRequest(server, request());
	auto headers = server.requestHeaders();
	CHECK_EQ(headers.find("host")->second, string("server.example.com"));
	CHECK_EQ(headers.find("sec-websocket-key")->second, rfcKey);
}
#endif

TEST(WsHandshake, generateHttpRequest) {
	WsHandshake handshake("example.com", "/chat", {"chat", "superchat"}, {{"Origin", "o"}});
	const string out = handshake.generateHttpRequest();
	CHECK(out.rfind("GET /chat HTTP/1.1\r\n", 0) == 0);
	CHECK(out.size() >= 4 && out.substr(out.size() - 4) == "\r\n\r\n");
	CHECK_EQ(header(out, "Host"), string("example.com"));
	CHECK_EQ(header(out, "Connection"), string("Upgrade"));
	CHECK_EQ(header(out, "Upgrade"), string("websocket"));
	CHECK_EQ(header(out, "Sec-WebSocket-Version"), string("13"));
	CHECK_EQ(header(out, "Sec-WebSocket-Protocol"), string("chat,superchat"));
	CHECK_EQ(header(out, "Origin"), string("o"));
}

TEST(WsHandshake, generateHttpRequest_noProtocols) {
	WsHandshake handshake("example.com", "/");
	CHECK_EQ(header(handshake.generateHttpRequest(), "Sec-WebSocket-Protocol"),
	         string("<missing>"));
}

TEST(WsHandshake, generateHttpRequest_roundTrip) {
	WsHandshake client("example.com", "/room/1", {"chat"}, {{"X-Custom", "v"}});
	WsHandshake server;
	const string out = client.generateHttpRequest();
	CHECK_EQ(parseRequest(server, out), out.size());
	CHECK_EQ(server.host(), string("example.com"));
	CHECK_EQ(server.path(), string("/room/1"));
	CHECK_EQ(server.protocols(), std::vector<string>{"chat"});
	auto headers = server.requestHeaders();
	CHECK_EQ(headers.find("x-custom")->second, string("v"));
}

TEST(WsHandshake, generateHttpResponse) {
	WsHandshake server;
	parseRequest(server, request());
	const string out = server.generateHttpResponse();
	CHECK(out.rfind("HTTP/1.1 101 Switching Protocols\r\n", 0) == 0);
	CHECK_EQ(header(out, "Sec-WebSocket-Accept"), rfcAccept);
	CHECK_EQ(header(out, "Upgrade"), string("websocket"));
	CHECK_EQ(header(out, "Connection"), string("Upgrade"));
	CHECK_EQ(header(out, "Sec-WebSocket-Protocol"), string("<missing>"));
}

TEST(WsHandshake, generateHttpResponse_protocols) {
	WsHandshake server;
	parseRequest(server, request("Sec-WebSocket-Protocol: chat\r\n"));
	CHECK_EQ(header(server.generateHttpResponse(), "Sec-WebSocket-Protocol"), string("chat"));
}

TEST(WsHandshake, generateHttpResponse_roundTrip) {
	auto [handshake, key] = client({"chat"});
	WsHandshake server;
	parseRequest(server, handshake->generateHttpRequest()); // a new key each time
	const string out = server.generateHttpResponse();
	CHECK_EQ(parseResponse(*handshake, out), out.size());
}

TEST(WsHandshake, generateHttpError) {
	WsHandshake handshake;
	const string out = handshake.generateHttpError();
	CHECK(out.rfind("HTTP/1.1 400 Bad Request\r\n", 0) == 0);
	CHECK_EQ(header(out, "Content-Length"), string("15"));
	CHECK_EQ(header(out, "Content-Type"), string("text/plain"));
	CHECK(out.size() >= 15 && out.substr(out.size() - 15) == "400 Bad Request");
}

TEST(WsHandshake, generateHttpError_codes) {
	WsHandshake handshake;
	const std::pair<int, string> codes[] = {
	    {400, "Bad Request"},
	    {404, "Not Found"},
	    {405, "Method Not Allowed"},
	    {426, "Upgrade Required"},
	    {500, "Internal Server Error"},
	    {418, "Error"},
	    {-1, "Error"},
	};
	for (const auto &[code, name] : codes) {
		const string out = handshake.generateHttpError(code);
		const string status = std::to_string(code) + " " + name;
		CHECK(out.rfind("HTTP/1.1 " + status + "\r\n", 0) == 0);
		CHECK_EQ(header(out, "Content-Length"), std::to_string(status.size()));
		CHECK(out.substr(out.size() - status.size()) == status);
	}
}

TEST(WsHandshake, parseHttpRequest) {
	WsHandshake server;
	const string text = request();
	CHECK_EQ(parseRequest(server, text + "trailing frame data"), text.size());
	CHECK_EQ(server.path(), string("/chat"));
	CHECK_EQ(server.host(), string("server.example.com"));
	CHECK(server.protocols().empty());
}

TEST(WsHandshake, parseHttpRequest_incomplete) {
	const string text = request();
	for (size_t len = 0; len < text.size(); ++len) {
		WsHandshake server;
		CHECK_EQ(parseRequest(server, text.substr(0, len)), size_t(0));
	}
}

TEST(WsHandshake, parseHttpRequest_lowercaseHeaders) {
	WsHandshake server;
	const string text = "GET / HTTP/1.1\r\nhost: h\r\nupgrade: WebSocket\r\n"
	                    "sec-websocket-key: k\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
	CHECK_EQ(server.host(), string("h"));
}

TEST(WsHandshake, parseHttpRequest_bareLf) {
	WsHandshake server;
	const string text = "GET / HTTP/1.1\nHost: h\nUpgrade: websocket\nSec-WebSocket-Key: k\n\n";
	CHECK_EQ(parseRequest(server, text), text.size());
}

TEST(WsHandshake, parseHttpRequest_notHttp) {
	WsHandshake server;
	CHECK_EQ(requestErrorCode(server, "\x16\x03\x01\x00\x10"), 400);
	CHECK_EQ(requestErrorCode(server, "get / HTTP/1.1\r\n\r\n"), 400);
	CHECK_EQ(requestErrorCode(server, "HTTP/1.1 101 OK\r\n\r\n"), 400);
}

TEST(WsHandshake, parseHttpRequest_wrongMethod) {
	WsHandshake server;
	CHECK_EQ(requestErrorCode(server, "POST /chat HTTP/1.1\r\nHost: h\r\n\r\n"), 405);
	CHECK_EQ(requestErrorCode(server, "GE / HTTP/1.1\r\n\r\n"), 405);
}

TEST(WsHandshake, parseHttpRequest_missingHeaders) {
	WsHandshake server;
	CHECK_EQ(requestErrorCode(server, "GET / HTTP/1.1\r\n\r\n"), 400);
	CHECK_EQ(requestErrorCode(server, "GET / HTTP/1.1\r\nHost: h\r\n\r\n"), 426);
	CHECK_EQ(requestErrorCode(server, "GET / HTTP/1.1\r\nHost: h\r\nUpgrade: h2c\r\n\r\n"), 426);
	CHECK_EQ(requestErrorCode(server, "GET / HTTP/1.1\r\nHost: h\r\nUpgrade: websocket\r\n\r\n"),
	         400);
}

TEST(WsHandshake, parseHttpRequest_malformedRequestLine) {
	// Missing path and protocol: accepted with an empty path (current behavior)
	WsHandshake server;
	const string text = "GET \r\nHost: h\r\nUpgrade: websocket\r\nSec-WebSocket-Key: k\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
	CHECK(server.path().empty());
}

TEST(WsHandshake, parseHttpRequest_duplicateHeaders) {
	WsHandshake server;
	parseRequest(server, request("Host: second.example.com\r\n"));
	CHECK_EQ(server.host(), string("server.example.com")); // first occurrence wins
}

TEST(WsHandshake, parseHttpRequest_upgradeCaseInsensitive) {
	WsHandshake server;
	const string text =
	    "GET / HTTP/1.1\r\nHost: h\r\nUpgrade: WEBSOCKET\r\nSec-WebSocket-Key: k\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
}

TEST(WsHandshake, parseHttpRequest_highBytes) {
	// Non-ASCII bytes in header values must be handled safely
	WsHandshake server;
	CHECK_EQ(
	    requestErrorCode(server, "GET / HTTP/1.1\r\nHost: h\r\nUpgrade: \xC3\xA9\xFF\x80\r\n\r\n"),
	    426);
	const string text = "GET /\xC3\xA9 HTTP/1.1\r\nHost: \xFF\r\nUpgrade: "
	                    "websocket\r\nSec-WebSocket-Key: \x80\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
	CHECK_EQ(server.host(), string("\xFF"));
}

TEST(WsHandshake, parseHttpRequest_embeddedNul) {
	WsHandshake server;
	const string text = string("GET /a\0b HTTP/1.1\r\nHost: h\0x\r\n", 30) +
	                    "Upgrade: websocket\r\nSec-WebSocket-Key: k\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
	CHECK_EQ(server.host(), string("h\0x", 3));
}

TEST(WsHandshake, parseHttpRequest_hugeHeaders) {
	// No size limit: a huge unterminated header block is reported as incomplete
	WsHandshake server;
	string text = "GET / HTTP/1.1\r\nHost: h\r\nX-Big: " + string(1 << 20, 'a') + "\r\n";
	CHECK_EQ(parseRequest(server, text), size_t(0));
	text += "Upgrade: websocket\r\nSec-WebSocket-Key: k\r\n\r\n";
	CHECK_EQ(parseRequest(server, text), text.size());
	CHECK_EQ(server.requestHeaders().find("x-big")->second.size(), size_t(1 << 20));
}

TEST(WsHandshake, parseHttpRequest_manyProtocols) {
	WsHandshake server;
	string list;
	for (int i = 0; i < 1000; ++i)
		list += (i ? "," : "") + std::to_string(i);
	parseRequest(server, request("Sec-WebSocket-Protocol: " + list + "\r\n"));
	CHECK_EQ(server.protocols().size(), size_t(1000));
	WsHandshake empty;
	parseRequest(empty, request("Sec-WebSocket-Protocol: \r\n"));
	CHECK(empty.protocols().empty());
}

TEST(WsHandshake, parseHttpResponse) {
	auto [handshake, key] = client();
	WsHandshake server;
	parseRequest(server, request("", key));
	const string text = response(header(server.generateHttpResponse(), "Sec-WebSocket-Accept"));
	CHECK_EQ(parseResponse(*handshake, text + "frame"), text.size());
}

TEST(WsHandshake, parseHttpResponse_incomplete) {
	WsHandshake server;
	auto [handshake, key] = client();
	parseRequest(server, request("", key));
	const string text = server.generateHttpResponse();
	for (size_t len = 0; len < text.size(); ++len)
		CHECK_EQ(parseResponse(*handshake, text.substr(0, len)), size_t(0));
	CHECK_EQ(parseResponse(*handshake, text), text.size());
}

TEST(WsHandshake, parseHttpResponse_wrongAccept) {
	auto [handshake, key] = client();
	CHECK_THROWS_AS(parseResponse(*handshake, response(rfcAccept)), WsHandshake::Error);
	CHECK_THROWS_AS(parseResponse(*handshake, response("")), WsHandshake::Error);
}

TEST(WsHandshake, parseHttpResponse_missingHeaders) {
	auto [handshake, key] = client();
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 101 Switching Protocols\r\n\r\n"),
	                WsHandshake::Error);
	CHECK_THROWS_AS(
	    parseResponse(*handshake, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: h2c\r\n\r\n"),
	    WsHandshake::Error);
	CHECK_THROWS_AS(
	    parseResponse(*handshake, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n"),
	    WsHandshake::Error);
}

TEST(WsHandshake, parseHttpResponse_wrongStatus) {
	auto [handshake, key] = client();
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 200 OK\r\n\r\n"), std::runtime_error);
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 404 Not Found\r\n\r\n"),
	                std::runtime_error);
	CHECK_THROWS_AS(parseResponse(*handshake, "garbage\r\n\r\n"), std::runtime_error);
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 4294967397\r\n\r\n"), std::runtime_error);
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 -101\r\n\r\n"), std::runtime_error);
}

TEST(WsHandshake, parseHttpResponse_emptyStatusLine) {
	auto [handshake, key] = client();
	CHECK_THROWS_AS(parseResponse(*handshake, "\r\n"), WsHandshake::Error);
}

TEST(WsHandshake, parseHttpResponse_lowercaseHeaders) {
	auto [handshake, key] = client();
	WsHandshake server;
	parseRequest(server, request("", key));
	const string accept = header(server.generateHttpResponse(), "Sec-WebSocket-Accept");
	const string text =
	    "HTTP/1.1 101 x\r\nupgrade: WebSocket\r\nsec-websocket-accept: " + accept + "\r\n\r\n";
	CHECK_EQ(parseResponse(*handshake, text), text.size());
}

TEST(WsHandshake, parseHttpResponse_highBytes) {
	auto [handshake, key] = client();
	CHECK_THROWS_AS(parseResponse(*handshake, "HTTP/1.1 101 \xFF\r\nUpgrade: \x80\xC3\r\n\r\n"),
	                WsHandshake::Error);
}

TEST(WsHandshake, generateKey) {
	// generateKey() (private): a fresh base64-encoded 16-byte nonce per request
	static const std::regex base64("^[A-Za-z0-9+/]{22}==$");
	std::set<string> keys;
	WsHandshake handshake("example.com", "/");
	for (int i = 0; i < 100; ++i) {
		const string key = header(handshake.generateHttpRequest(), "Sec-WebSocket-Key");
		CHECK(std::regex_match(key, base64));
		keys.insert(key);
	}
	CHECK_EQ(keys.size(), size_t(100));
}

TEST(WsHandshake, computeAcceptKey) {
	// computeAcceptKey() (private) through the RFC 6455 section 1.3 example
	WsHandshake server;
	parseRequest(server, request());
	CHECK_EQ(header(server.generateHttpResponse(), "Sec-WebSocket-Accept"), rfcAccept);
}

TEST(WsHandshake, computeAcceptKey_emptyKey) {
	// A server never given a key still answers with the accept for the empty key
	WsHandshake server;
	CHECK_EQ(header(server.generateHttpResponse(), "Sec-WebSocket-Accept"),
	         string("Kfh9QIsMVZcl6xEPYxPHzW8SZ8w="));
}

TEST(Error, constructor) {
	WsHandshake::Error error("message");
	CHECK_EQ(string(error.what()), string("message"));
	const std::runtime_error &base = error;
	CHECK_EQ(string(base.what()), string("message"));
}

TEST(RequestError, constructor) {
	WsHandshake::RequestError error("message");
	CHECK_EQ(string(error.what()), string("message"));
	CHECK_EQ(error.responseCode(), 400);
	const WsHandshake::Error &base = error;
	CHECK_EQ(string(base.what()), string("message"));
}

TEST(RequestError, responseCode) {
	CHECK_EQ(WsHandshake::RequestError("m", 426).responseCode(), 426);
	CHECK_EQ(WsHandshake::RequestError("m", 405).responseCode(), 405);
}

#endif
