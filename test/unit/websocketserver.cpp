/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#if RTC_ENABLE_WEBSOCKET

using namespace rtc;
using namespace std::chrono_literals;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 5000ms) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

WebSocketServer::Configuration loopback() {
	WebSocketServer::Configuration config;
	config.port = 0;
	config.bindAddress = "127.0.0.1";
	return config;
}

string urlFor(const WebSocketServer &server, const string &path = "/") {
	return "ws://127.0.0.1:" + std::to_string(server.port()) + path;
}

} // namespace

TEST(WebSocketServer, constructor) {
	WebSocketServer server(loopback());
	CHECK_NE(server.port(), uint16_t(0)); // ephemeral port assigned
}

TEST(WebSocketServer, constructor_fixedPortInUse) {
	WebSocketServer first(loopback());
	auto config = loopback();
	config.port = first.port();
	CHECK_THROWS(WebSocketServer(config));
}

TEST(WebSocketServer, constructor_tlsConfiguration) {
	auto config = loopback();
	config.enableTls = true;
	config.certificatePemFile = "/nonexistent/cert.pem"; // key missing
	CHECK_THROWS_AS(WebSocketServer(config), std::invalid_argument);
	config.keyPemFile = "/nonexistent/key.pem";
	CHECK_THROWS(WebSocketServer(config));
}

TEST(WebSocketServer, constructor_invalidBindAddress) {
	auto config = loopback();
	config.bindAddress = "256.256.256.256";
	CHECK_THROWS(WebSocketServer(config));
}

TEST(WebSocketServer, destructor) {
	uint16_t port = 0;
	{
		WebSocketServer server(loopback());
		port = server.port();
	}
	// The port is released
	auto config = loopback();
	config.port = port;
	CHECK_NOTHROW(WebSocketServer(config));
}

TEST(WebSocketServer, stop) {
	WebSocketServer server(loopback());
	std::atomic<int> clients = 0;
	server.onClient([&](shared_ptr<WebSocket>) { ++clients; });
	const string url = urlFor(server);
	server.stop();
	server.stop(); // idempotent
	std::atomic<int> closed = 0;
	WebSocket ws;
	ws.onClosed([&]() { ++closed; });
	ws.open(url);
	CHECK(waitFor([&]() { return closed == 1; }));
	CHECK_EQ(clients.load(), 0);
}

TEST(WebSocketServer, port) {
	WebSocketServer server(loopback());
	const uint16_t port = server.port();
	CHECK_EQ(server.port(), port);
	server.stop();
	CHECK_EQ(server.port(), port); // still reported after stop
}

TEST(WebSocketServer, onClient) {
	auto config = loopback();
	config.maxMessageSize = 64;
	config.connectionTimeout = 2000ms;
	WebSocketServer server(config);
	std::mutex mutex;
	std::vector<shared_ptr<WebSocket>> clients;
	server.onClient([&](shared_ptr<WebSocket> ws) {
		std::lock_guard lock(mutex);
		clients.push_back(ws);
	});
	WebSocket a, b;
	a.open(urlFor(server, "/a"));
	b.open(urlFor(server, "/b"));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return clients.size() == 2 && clients[0]->isOpen() && clients[1]->isOpen();
	}));
	std::lock_guard lock(mutex);
	// The server configuration is propagated to the incoming sockets
	CHECK_EQ(clients[0]->maxMessageSize(), size_t(64));
	std::vector<string> paths = {*clients[0]->path(), *clients[1]->path()};
	std::sort(paths.begin(), paths.end());
	CHECK_EQ(paths, (std::vector<string>{"/a", "/b"}));
	for (auto &c : clients)
		c->resetCallbacks();
}

TEST(WebSocketServer, onClient_replaced) {
	WebSocketServer server(loopback());
	std::atomic<int> first = 0, second = 0;
	server.onClient([&](shared_ptr<WebSocket>) { ++first; });
	server.onClient([&](shared_ptr<WebSocket>) { ++second; });
	WebSocket ws;
	ws.open(urlFor(server));
	CHECK(waitFor([&]() { return second == 1; }));
	CHECK_EQ(first.load(), 0);
}

TEST(WebSocketServer, onClient_callbackThrows) {
	WebSocketServer server(loopback());
	std::atomic<int> calls = 0;
	server.onClient([&](shared_ptr<WebSocket>) {
		++calls;
		throw std::runtime_error("refused");
	});
	WebSocket a;
	a.open(urlFor(server));
	CHECK(waitFor([&]() { return calls == 1; }));
	// The server keeps accepting
	WebSocket b;
	b.open(urlFor(server));
	CHECK(waitFor([&]() { return calls == 2; }));
}

#endif
