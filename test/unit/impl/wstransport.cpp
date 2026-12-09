/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/httpproxytransport.hpp"
#include "impl/tcptransport.hpp"
#include "impl/wshandshake.hpp"
#include "impl/wstransport.hpp"

#if RTC_ENABLE_WEBSOCKET

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

template <typename F> bool waitFor(F condition, std::chrono::milliseconds timeout = 5s) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!condition()) {
		if (std::chrono::steady_clock::now() > end)
			return condition();
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

int rawListen(uint16_t &port) {
	int sock = ::socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	::bind(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
	::listen(sock, 4);
	socklen_t len = sizeof(addr);
	::getsockname(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
	port = ntohs(addr.sin_port);
	return sock;
}

int rawAccept(int listener) {
	struct pollfd pfd = {listener, POLLIN, 0};
	if (::poll(&pfd, 1, 3000) <= 0)
		return -1;
	return ::accept(listener, nullptr, nullptr);
}

int rawConnect(uint16_t port) {
	int sock = ::socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	::connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
	return sock;
}

string rawRead(int sock, size_t size, int timeoutMs = 3000) {
	string result;
	while (result.size() < size) {
		struct pollfd pfd = {sock, POLLIN, 0};
		if (::poll(&pfd, 1, timeoutMs) <= 0)
			break;
		char buffer[65536];
		ssize_t len = ::recv(sock, buffer, std::min(sizeof(buffer), size - result.size()), 0);
		if (len <= 0)
			break;
		result.append(buffer, size_t(len));
	}
	return result;
}

// Reads whatever arrives within the timeout
string rawDrain(int sock, int timeoutMs = 50) {
	string result;
	while (true) {
		struct pollfd pfd = {sock, POLLIN, 0};
		if (::poll(&pfd, 1, timeoutMs) <= 0)
			break;
		char buffer[65536];
		ssize_t len = ::recv(sock, buffer, sizeof(buffer), 0);
		if (len <= 0)
			break;
		result.append(buffer, size_t(len));
	}
	return result;
}

string rawReadHttp(int sock) {
	string result;
	while (result.find("\r\n\r\n") == string::npos) {
		string c = rawRead(sock, 1);
		if (c.empty())
			break;
		result += c;
	}
	return result;
}

message_ptr bytes(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size());
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

// Builds a raw WebSocket frame
string frame(uint8_t opcode, const string &payload, bool fin = true, bool mask = false,
             int lengthForm = 0, uint64_t declaredLength = UINT64_MAX) {
	const uint64_t length = declaredLength != UINT64_MAX ? declaredLength : payload.size();
	string out;
	out += char((fin ? 0x80 : 0) | (opcode & 0x0F));
	const char maskBit = mask ? char(0x80) : 0;
	if (lengthForm == 0)
		lengthForm = length < 126 ? 7 : length <= 0xFFFF ? 16 : 64;
	if (lengthForm == 7) {
		out += char(maskBit | char(length));
	} else if (lengthForm == 16) {
		out += char(maskBit | 126);
		out += char((length >> 8) & 0xFF);
		out += char(length & 0xFF);
	} else {
		out += char(maskBit | 127);
		for (int i = 7; i >= 0; --i)
			out += char((length >> (8 * i)) & 0xFF);
	}
	string data = payload;
	if (mask) {
		const char key[4] = {0x12, 0x34, 0x56, 0x78};
		out.append(key, 4);
		for (size_t i = 0; i < data.size(); ++i)
			data[i] ^= key[i % 4];
	}
	return out + data;
}

struct ParsedFrame {
	uint8_t opcode = 0;
	bool fin = false;
	bool masked = false;
	string payload;
	size_t headerLength = 0;
};

// Parses an outgoing frame, returns false if incomplete
bool parse(const string &data, ParsedFrame &f, size_t &consumed) {
	if (data.size() < 2)
		return false;
	auto u = [&](size_t i) { return uint8_t(data[i]); };
	f.fin = (u(0) & 0x80) != 0;
	f.opcode = u(0) & 0x0F;
	f.masked = (u(1) & 0x80) != 0;
	uint64_t length = u(1) & 0x7F;
	size_t pos = 2;
	if (length == 126) {
		length = (uint64_t(u(2)) << 8) | u(3);
		pos = 4;
	} else if (length == 127) {
		length = 0;
		for (int i = 0; i < 8; ++i)
			length = (length << 8) | u(2 + i);
		pos = 10;
	}
	char key[4] = {};
	if (f.masked) {
		for (int i = 0; i < 4; ++i)
			key[i] = data[pos + i];
		pos += 4;
	}
	if (data.size() < pos + length)
		return false;
	f.headerLength = pos;
	f.payload = data.substr(pos, length);
	if (f.masked)
		for (size_t i = 0; i < f.payload.size(); ++i)
			f.payload[i] ^= key[i % 4];
	consumed = pos + length;
	return true;
}

std::vector<ParsedFrame> readFrames(int sock, size_t count, int timeoutMs = 3000) {
	std::vector<ParsedFrame> frames;
	string buffer;
	const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	while (frames.size() < count && std::chrono::steady_clock::now() < end) {
		ParsedFrame f;
		size_t consumed;
		if (parse(buffer, f, consumed)) {
			frames.push_back(f);
			buffer.erase(0, consumed);
			continue;
		}
		string more = rawDrain(sock, 20);
		buffer += more;
	}
	return frames;
}

struct Received {
	Message::Type type;
	string data;
};

// WebSocket endpoint over a real TCP connection, with the raw peer socket
struct Endpoint {
	explicit Endpoint(bool client, WebSocketConfiguration config = {}) {
		uint16_t port;
		int listener = rawListen(port);
		if (client) {
			auto active = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(port), nullptr);
			std::atomic<bool> connected = false;
			active->onStateChange([&](Transport::State s) {
				if (s == Transport::State::Connected)
					connected = true;
			});
			active->start();
			peer = rawAccept(listener);
			waitFor([&] { return connected.load(); });
			active->onStateChange(nullptr);
			tcp = active;
			handshake = std::make_shared<WsHandshake>("localhost", "/chat");
		} else {
			peer = rawConnect(port);
			int sock = rawAccept(listener);
			tcp = std::make_shared<TcpTransport>(sock, nullptr);
			tcp->start();
			handshake = std::make_shared<WsHandshake>();
		}
		::close(listener);

		ws = std::make_shared<WsTransport>(
		    tcp, handshake, config,
		    [this](message_ptr m) {
			    std::lock_guard lock(mutex);
			    if (m)
				    received.push_back({m->type, str(m)});
			    else
				    closed = true;
		    },
		    [this](Transport::State s) { state = s; });
	}

	~Endpoint() {
		ws->onStateChange(nullptr);
		ws->onRecv(nullptr);
		ws.reset();
		tcp.reset();
		if (peer >= 0)
			::close(peer);
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	// Performs the opening handshake
	void open() {
		ws->start();
		if (ws->isClient()) {
			string request = rawReadHttp(peer);
			WsHandshake server;
			server.parseHttpRequest(reinterpret_cast<const byte *>(request.data()), request.size());
			ws->incoming(bytes(server.generateHttpResponse()));
		} else {
			WsHandshake client("localhost", "/chat");
			ws->incoming(bytes(client.generateHttpRequest()));
			response = rawReadHttp(peer);
		}
	}

	void feed(const string &data) { ws->incoming(bytes(data)); }

	std::vector<Received> messages() {
		std::lock_guard lock(mutex);
		return received;
	}

	int peer = -1;
	shared_ptr<TcpTransport> tcp;
	shared_ptr<WsHandshake> handshake;
	shared_ptr<WsTransport> ws;
	string response;
	std::mutex mutex;
	std::vector<Received> received;
	std::atomic<bool> closed = false;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
};

} // namespace

TEST(WsTransport, constructor) {
	Endpoint server(false);
	CHECK(!server.ws->isClient()); // passive TCP: server side
	CHECK(server.ws->state() == Transport::State::Disconnected);

	Endpoint client(true);
	CHECK(client.ws->isClient()); // active TCP: client side
}

TEST(WsTransport, constructor_overHttpProxy) {
	uint16_t port;
	int listener = rawListen(port);
	auto tcp = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(port), nullptr);
	auto proxy = std::make_shared<HttpProxyTransport>(tcp, "example.com", "80", nullptr);
	WsTransport ws(proxy, std::make_shared<WsHandshake>("example.com"), {}, nullptr, nullptr);
	CHECK(ws.isClient()); // the proxy transport is always active
	::close(listener);
}

TEST(wstransport, move) {
	// The lower transport, handshake and callbacks are moved into the transport: the recv
	// callback given to the constructor receives the messages
	Endpoint server(false);
	server.open();
	server.feed(frame(1, "moved", true, true));
	CHECK_EQ(server.messages().size(), size_t(1));
}

TEST(wstransport, mMaxMessageSize) {
	WebSocketConfiguration config;
	config.maxMessageSize = 200;
	Endpoint server(false, config);
	server.open();
	server.feed(frame(2, string(300, 'a'), true, true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data, string(200, 'a')); // truncated to the configured limit
}

TEST(WsTransport, destructor) {
	auto server = std::make_unique<Endpoint>(false);
	server->open();
	CHECK_NOTHROW(server.reset());
}

TEST(WsTransport, start) {
	Endpoint server(false);
	server.ws->start();
	CHECK(server.state == Transport::State::Connecting);
	CHECK(rawDrain(server.peer).empty()); // the server waits for the request

	Endpoint client(true);
	client.ws->start();
	CHECK(client.state == Transport::State::Connecting);
	string request = rawReadHttp(client.peer);
	CHECK_EQ(request.rfind("GET /chat HTTP/1.1\r\n", 0), size_t(0));
	CHECK(request.find("Upgrade: websocket") != string::npos);
	CHECK(request.find("Sec-WebSocket-Key: ") != string::npos);
}

TEST(WsTransport, stop) {
	Endpoint server(false);
	server.ws->stop(); // not connected: nothing happens
	CHECK(rawDrain(server.peer).empty());

	server.open();
	server.ws->stop();
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(int(frames[0].opcode), 8); // CLOSE
	CHECK(frames[0].payload.empty());
	CHECK(!frames[0].masked); // server frames are not masked
}

TEST(WsTransport, send) {
	Endpoint server(false);
	server.open();
	CHECK(server.ws->send(make_message(5, Message::Binary)));
	auto text = bytes("hello");
	text->type = Message::String;
	CHECK(server.ws->send(text));
	auto frames = readFrames(server.peer, 2);
	CHECK_EQ(frames.size(), size_t(2));
	CHECK_EQ(int(frames[0].opcode), 2);
	CHECK_EQ(frames[0].payload, string(5, '\0'));
	CHECK_EQ(int(frames[1].opcode), 1);
	CHECK_EQ(frames[1].payload, string("hello"));
	CHECK(frames[1].fin);
}

TEST(WsTransport, send_notOpen) {
	Endpoint server(false);
	CHECK_THROWS_AS(server.ws->send(bytes("x")), std::runtime_error);
}

TEST(WsTransport, send_null) {
	Endpoint server(false);
	server.open();
	CHECK(!server.ws->send(nullptr));
}

TEST(WsTransport, send_extendedLength16) {
	Endpoint server(false);
	server.open();
	const string payload(300, 'm');
	server.ws->send(bytes(payload));
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(frames[0].headerLength, size_t(4));
	CHECK_EQ(frames[0].payload, payload);
}

TEST(WsTransport, send_maskedByClient) {
	Endpoint client(true);
	client.open();
	CHECK(client.state == Transport::State::Connected);
	client.ws->send(bytes("secret"));
	auto frames = readFrames(client.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK(frames[0].masked);
	CHECK_EQ(frames[0].payload, string("secret"));
}

TEST(WsTransport, close) {
	Endpoint server(false);
	server.open();
	server.ws->close();
	server.ws->close(); // a single close frame is sent
	auto frames = readFrames(server.peer, 2, 100);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK(server.state == Transport::State::Connected); // until the peer answers or timeout
}

TEST(WsTransport, close_lowerClosed) {
	Endpoint server(false);
	server.open();
	server.tcp->onRecv(nullptr); // the WebSocket transport is not notified of the TCP close
	::close(std::exchange(server.peer, -1));
	CHECK(waitFor([&] { return server.tcp->state() == Transport::State::Disconnected; }));
	CHECK(server.state == Transport::State::Connected);
	// Sending the close frame fails, the transport goes to disconnected immediately
	server.ws->close();
	CHECK(server.state == Transport::State::Disconnected);
}

TEST(WsTransport, incoming) {
	Endpoint server(false);
	server.open();
	CHECK(server.state == Transport::State::Connected);
	CHECK_EQ(server.response.rfind("HTTP/1.1 101 Switching Protocols\r\n", 0), size_t(0));

	server.feed(frame(1, "text", true, true) + frame(2, "binary", true, false));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(2));
	CHECK(messages[0].type == Message::String);
	CHECK_EQ(messages[0].data, string("text"));
	CHECK(messages[1].type == Message::Binary);
	CHECK_EQ(messages[1].data, string("binary"));
}

TEST(WsTransport, incoming_handshakeSplit) {
	Endpoint server(false);
	server.ws->start();
	WsHandshake client("localhost", "/chat");
	string request = client.generateHttpRequest() + frame(1, "early", true, true);
	for (char c : request)
		server.feed(string(1, c));
	CHECK(server.state == Transport::State::Connected);
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data, string("early"));
}

TEST(WsTransport, incoming_handshakeWithTrailingFrame) {
	Endpoint server(false);
	server.ws->start();
	WsHandshake client("localhost", "/chat");
	server.feed(client.generateHttpRequest() + frame(2, "data", true, true));
	CHECK(server.state == Transport::State::Connected);
	CHECK_EQ(server.messages().size(), size_t(1));
}

TEST(WsTransport, incoming_invalidRequest) {
	Endpoint server(false);
	server.ws->start();
	server.feed("POST / HTTP/1.1\r\nHost: x\r\n\r\n");
	CHECK(server.state == Transport::State::Failed);
	string response = rawReadHttp(server.peer);
	CHECK_EQ(response.rfind("HTTP/1.1 405", 0), size_t(0));
}

TEST(WsTransport, incoming_missingUpgrade) {
	Endpoint server(false);
	server.ws->start();
	server.feed("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
	CHECK(server.state == Transport::State::Failed);
	CHECK_EQ(rawReadHttp(server.peer).rfind("HTTP/1.1 426", 0), size_t(0));
}

TEST(WsTransport, incoming_invalidResponse) {
	Endpoint client(true);
	client.ws->start();
	rawReadHttp(client.peer);
	client.feed("HTTP/1.1 200 OK\r\n\r\n");
	CHECK(client.state == Transport::State::Failed);
}

TEST(WsTransport, incoming_badAcceptKey) {
	Endpoint client(true);
	client.ws->start();
	rawReadHttp(client.peer);
	client.feed("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
	            "Upgrade\r\nSec-WebSocket-Accept: AAAA\r\n\r\n");
	CHECK(client.state == Transport::State::Failed);
}

TEST(WsTransport, incoming_unterminatedHandshakeIsBuffered) {
	// No CRLFCRLF: the request is buffered without any limit while connecting
	Endpoint server(false);
	server.ws->start();
	server.feed("GET / HTTP/1.1\r\n");
	const string header = "X-Filler: " + string(1000, 'f') + "\r\n";
	string chunk;
	for (int i = 0; i < 64; ++i)
		chunk += header;
	for (int i = 0; i < 16; ++i) // 1 MiB of headers
		server.feed(chunk);
	CHECK(server.state == Transport::State::Connecting);
}

TEST(WsTransport, incoming_dropWhenDisconnected) {
	Endpoint server(false);
	server.feed(frame(1, "x")); // not started: dropped
	CHECK(server.messages().empty());
	CHECK(server.state == Transport::State::Disconnected);
}

TEST(WsTransport, incoming_null) {
	Endpoint server(false);
	server.open();
	server.ws->incoming(nullptr);
	CHECK(server.state == Transport::State::Disconnected);
	CHECK(server.closed);
}

TEST(WsTransport, incoming_nullWhileConnecting) {
	Endpoint server(false);
	server.ws->start();
	server.ws->incoming(nullptr);
	CHECK(server.state == Transport::State::Failed);
}

TEST(WsTransport, incoming_idleSendsPing) {
	Endpoint server(false);
	server.open();
	server.ws->incoming(make_message(0));
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(int(frames[0].opcode), 9); // PING
	CHECK_EQ(frames[0].payload.size(), size_t(4));
}

TEST(WsTransport, sendHttpRequest) {
	Endpoint client(true);
	client.ws->start();
	string request = rawReadHttp(client.peer);
	CHECK(request.find("Host: localhost\r\n") != string::npos);
	CHECK(request.find("Sec-WebSocket-Version: 13\r\n") != string::npos);
}

TEST(WsTransport, sendHttpResponse) {
	Endpoint server(false);
	server.open();
	CHECK(server.response.find("Sec-WebSocket-Accept: ") != string::npos);
	CHECK(server.response.find("Upgrade: websocket\r\n") != string::npos);
}

TEST(WsTransport, sendHttpError) {
	Endpoint server(false);
	server.ws->start();
	server.feed("GET / HTTP/1.1\r\nUpgrade: websocket\r\n\r\n"); // no host
	string response = rawReadHttp(server.peer);
	CHECK_EQ(response.rfind("HTTP/1.1 400", 0), size_t(0));
}

TEST(WsTransport, parseFrame) {
	Endpoint server(false);
	server.open();
	server.feed(frame(2, "unmasked", true, false));
	server.feed(frame(2, "masked", true, true));
	server.feed(frame(2, "", true, true)); // empty
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(3));
	CHECK_EQ(messages[0].data, string("unmasked"));
	CHECK_EQ(messages[1].data, string("masked"));
	CHECK(messages[2].data.empty());
}

TEST(WsTransport, parseFrame_extendedLength16) {
	Endpoint server(false);
	server.open();
	const string payload(1000, 'e');
	server.feed(frame(2, payload, true, true));
	// Non-minimal encoding of a short length is accepted
	server.feed(frame(2, "short", true, true, 16));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(messages[0].data, payload);
	CHECK_EQ(messages[1].data, string("short"));
}

TEST(WsTransport, parseFrame_truncated) {
	Endpoint server(false);
	server.open();
	const string full = frame(2, string(1000, 't'), true, true);
	// Every prefix is incomplete: nothing is delivered until the last byte
	for (size_t i = 0; i < full.size(); ++i) {
		server.feed(full.substr(i, 1));
		CHECK_EQ(server.messages().size(), size_t(i + 1 == full.size() ? 1 : 0));
	}
	{ auto m = server.messages(); CHECK_EQ(m[0].data, string(1000, 't')); }
}

TEST(WsTransport, parseFrame_truncatedHeaders) {
	Endpoint server(false);
	server.open();
	server.feed(string("\x82", 1));             // 1 byte
	server.feed(string("\x7E\x01", 2));         // partial 16-bit length
	CHECK(server.messages().empty());
	server.feed(string("\x00", 1) + string(256, 'x'));
	CHECK_EQ(server.messages().size(), size_t(1));
	{ auto m = server.messages(); CHECK_EQ(m[0].data.size(), size_t(256)); }
}

TEST(WsTransport, parseFrame_truncatedMaskingKey) {
	Endpoint server(false);
	server.open();
	server.feed(string("\x82\x83\x01\x02", 4)); // masked, only 2 of 4 key bytes
	CHECK(server.messages().empty());
	server.feed(string("\x03\x04", 2) + string("\x01\x02\x03", 3));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data, string("\0\0\0", 3));
}

TEST(WsTransport, parseFrame_oversizedIsTruncatedAndSkipped) {
	WebSocketConfiguration config;
	config.maxMessageSize = 1000;
	Endpoint server(false, config);
	server.open();
	// Declared length 3000 > max: the first 1000 bytes are delivered, the rest is ignored even
	// when it arrives in later reads, then parsing resumes on the next frame
	string payload(3000, 'o');
	for (size_t i = 0; i < payload.size(); ++i)
		payload[i] = char('a' + i % 26);
	string data = frame(2, payload, true, false);
	server.feed(data.substr(0, 1500));
	server.feed(data.substr(1500, 1000));
	server.feed(data.substr(2500) + frame(1, "next", true, true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(messages[0].data, payload.substr(0, 1000));
	CHECK_EQ(messages[1].data, string("next"));
}

#if 0 // BUG: misaligned uint64_t load of the 64-bit extended length (UBSan abort, wstransport.cpp:267)
TEST(WsTransport, parseFrame_extendedLength64) {
	Endpoint server(false);
	server.open();
	const string payload(70000, 'L');
	server.feed(frame(2, payload, true, true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0].data == payload);
}

TEST(WsTransport, parseFrame_hugeLength) {
	WebSocketConfiguration config;
	config.maxMessageSize = 1000;
	Endpoint server(false, config);
	server.open();
	// 64-bit length of 2^40: truncated to the max size once enough data is buffered
	server.feed(frame(2, string(1000, 'h'), true, false, 64, uint64_t(1) << 40));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data.size(), size_t(1000));
	server.feed(frame(1, "ignored", true, false)); // part of the declared payload
	CHECK_EQ(server.messages().size(), size_t(1));
}

TEST(WsTransport, parseFrame_lengthWrapsAround) {
	WebSocketConfiguration config;
	config.maxMessageSize = 1000;
	Endpoint server(false, config);
	server.open();
	// With a declared length of 2^64 - 10 and a 10-byte header, "frame.payload + length - buffer"
	// wraps around to 0 (pointer overflow): parseFrame() reports an incomplete frame forever, the
	// truncated message is never delivered and every later read is appended to the buffer without
	// bound. A length of 2^64 - 2 returns 8 instead, so the payload is re-parsed as frames.
	// Expected: the truncated message is delivered and the following data is ignored.
	server.feed(frame(2, string(1000, 'w'), true, false, 64, UINT64_MAX - 9));
	for (int i = 0; i < 4; ++i)
		server.feed(frame(1, "lost", true, false));
	CHECK_EQ(server.messages().size(), size_t(1));
}
#endif

#if 0 // BUG: misaligned uint64_t store of the 64-bit extended length (UBSan abort, wstransport.cpp:390)
TEST(WsTransport, sendFrame_extendedLength64) {
	Endpoint server(false);
	server.open();
	const string payload(70000, 'S');
	server.ws->send(bytes(payload));
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(frames[0].headerLength, size_t(10));
	CHECK(frames[0].payload == payload);
}
#endif

TEST(WsTransport, parseFrame_controlFrameTooLong) {
	// RFC 6455 5.5: control frames MUST have a payload length of 125 bytes or less. The frame is
	// accepted anyway and the whole payload is echoed back in the pong.
	Endpoint server(false);
	server.open();
	const string payload(300, 'c');
	server.feed(frame(9, payload, true, true));
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(int(frames[0].opcode), 10);
	CHECK_EQ(frames[0].payload, payload);
}

TEST(WsTransport, recvFrame) {
	Endpoint server(false);
	server.open();
	// Fragmented text message
	server.feed(frame(1, "Hel", false, true));
	server.feed(frame(0, "lo, ", false, true));
	server.feed(frame(0, "world", true, true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0].type == Message::String);
	CHECK_EQ(messages[0].data, string("Hello, world"));
}

TEST(WsTransport, recvFrame_fragmentedBinary) {
	Endpoint server(false);
	server.open();
	server.feed(frame(2, "ab", false) + frame(0, "cd", false) + frame(0, "", true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0].type == Message::Binary);
	CHECK_EQ(messages[0].data, string("abcd"));
}

TEST(WsTransport, recvFrame_unfinishedMessage) {
	Endpoint server(false);
	server.open();
	// A new data frame while a fragmented message is pending: the pending part is delivered
	server.feed(frame(1, "partial", false));
	server.feed(frame(2, "complete", true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(2));
	CHECK(messages[0].type == Message::String);
	CHECK_EQ(messages[0].data, string("partial"));
	CHECK(messages[1].type == Message::Binary);
	CHECK_EQ(messages[1].data, string("complete"));
}

TEST(WsTransport, recvFrame_continuationTooLarge) {
	WebSocketConfiguration config;
	config.maxMessageSize = 300;
	Endpoint server(false, config);
	server.open();
	server.feed(frame(2, string(200, 'a'), false));
	server.feed(frame(0, string(200, 'b'), false));
	server.feed(frame(0, string(200, 'c'), true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data, string(200, 'a') + string(100, 'b'));
}

TEST(WsTransport, recvFrame_orphanContinuation) {
	// A continuation frame without a preceding data frame should fail the connection (RFC 6455
	// 5.4), it is delivered as a message instead, typed from the uninitialized mPartialOpcode
	Endpoint server(false);
	server.open();
	server.feed(frame(0, "orphan", true, true));
	auto messages = server.messages();
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(messages[0].data, string("orphan"));
	CHECK(server.state == Transport::State::Connected);
}

TEST(WsTransport, recvFrame_ping) {
	Endpoint server(false);
	server.open();
	server.feed(frame(9, "are you there", true, true));
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(int(frames[0].opcode), 10); // PONG
	CHECK_EQ(frames[0].payload, string("are you there"));
}

TEST(WsTransport, recvFrame_close) {
	Endpoint server(false);
	server.open();
	server.feed(frame(8, string("\x03\xE8", 2), true, true)); // close with code 1000
	CHECK(server.state == Transport::State::Disconnected);
	auto frames = readFrames(server.peer, 1);
	CHECK_EQ(frames.size(), size_t(1));
	CHECK_EQ(int(frames[0].opcode), 8); // close is answered
}

TEST(WsTransport, recvFrame_closeWithoutCode) {
	Endpoint server(false);
	server.open();
	server.feed(frame(8, "", true, true));
	CHECK(server.state == Transport::State::Disconnected);
	server.feed(frame(1, "after", true, true)); // dropped
	CHECK(server.messages().empty());
}

TEST(WsTransport, recvFrame_unknownOpcode) {
	for (uint8_t opcode : {3, 4, 5, 6, 7, 11, 12, 13, 14, 15}) {
		Endpoint server(false);
		server.open();
		server.feed(frame(opcode, "?", true, true));
		auto frames = readFrames(server.peer, 1);
		CHECK_EQ(frames.size(), size_t(1));
		CHECK_EQ(int(frames[0].opcode), 8); // the connection is closed
		CHECK(server.messages().empty());
	}
}

TEST(WsTransport, recvFrame_reservedBitsIgnored) {
	Endpoint server(false);
	server.open();
	string data = frame(2, "rsv", true, true);
	data[0] = char(uint8_t(data[0]) | 0x70); // RSV1-3 set without negotiated extension
	server.feed(data);
	CHECK_EQ(server.messages().size(), size_t(1));
}

TEST(WsTransport, sendFrame) {
	Endpoint client(true);
	client.open();
	// Masked frames from the client side for all length encodings
	for (size_t size : {size_t(0), size_t(125), size_t(126), size_t(65535)}) {
		string payload(size, '\0');
		for (size_t i = 0; i < size; ++i)
			payload[i] = char(i * 7);
		client.ws->send(bytes(payload));
		auto frames = readFrames(client.peer, 1);
		CHECK_EQ(frames.size(), size_t(1));
		CHECK(frames[0].masked);
		CHECK_EQ(frames[0].headerLength, size_t(size < 126 ? 6 : 8));
		CHECK(frames[0].payload == payload);
	}
}

TEST(WsTransport, addOutstandingPing) {
	WebSocketConfiguration config;
	config.maxOutstandingPings = 2;
	Endpoint server(false, config);
	server.open();
	server.ws->incoming(make_message(0));
	server.ws->incoming(make_message(0));
	CHECK(server.state == Transport::State::Connected);
	server.feed(frame(10, "", true, true)); // pong resets the counter
	server.ws->incoming(make_message(0));
	server.ws->incoming(make_message(0));
	CHECK(server.state == Transport::State::Connected);
	server.ws->incoming(make_message(0)); // third unanswered ping
	CHECK(server.state == Transport::State::Failed);
}

TEST(WsTransport, addOutstandingPing_unlimited) {
	Endpoint server(false);
	server.open();
	for (int i = 0; i < 10; ++i)
		server.ws->incoming(make_message(0));
	CHECK(server.state == Transport::State::Connected);
}

#endif
