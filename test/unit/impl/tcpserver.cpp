/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/tcpserver.hpp"
#include "impl/tcptransport.hpp"

#if RTC_ENABLE_WEBSOCKET

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

int rawConnect(uint16_t port) {
	int sock = ::socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (::connect(sock, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
		::close(sock);
		return -1;
	}
	return sock;
}

uint16_t localPort(int sock) {
	struct sockaddr_in addr = {};
	socklen_t len = sizeof(addr);
	::getsockname(sock, reinterpret_cast<struct sockaddr *>(&addr), &len);
	return ntohs(addr.sin_port);
}

} // namespace

TEST(TcpServer, constructor) {
	TcpServer server(0, "127.0.0.1");
	CHECK_NE(server.port(), uint16_t(0)); // ephemeral port is retrieved
}

TEST(TcpServer, constructor_portInUse) {
	TcpServer first(0, "127.0.0.1");
	CHECK_THROWS_AS(TcpServer(first.port(), "127.0.0.1"), std::runtime_error);
}

TEST(TcpServer, constructor_fixedPort) {
	uint16_t port;
	{
		TcpServer probe(0, "127.0.0.1");
		port = probe.port();
	}
	TcpServer server(port, "127.0.0.1"); // SO_REUSEADDR allows immediate reuse
	CHECK_EQ(server.port(), port);
}

TEST(TcpServer, constructor_unavailableAddress) {
	// TEST-NET-1 address that is not assigned locally: bind fails without any traffic
	CHECK_THROWS_AS(TcpServer(0, "192.0.2.1"), std::runtime_error);
}

TEST(TcpServer, destructor) {
	uint16_t port;
	{
		TcpServer server(0, "127.0.0.1");
		port = server.port();
	}
	CHECK_EQ(rawConnect(port), -1); // socket is closed
}

TEST(TcpServer, accept) {
	TcpServer server(0, "127.0.0.1");
	int client = rawConnect(server.port());
	CHECK_GE(client, 0);

	auto transport = server.accept();
	CHECK(transport != nullptr);
	CHECK(!transport->isActive());
	CHECK_EQ(transport->remoteAddress(), "127.0.0.1:" + std::to_string(localPort(client)));
	transport.reset();
	::close(client);
}

TEST(TcpServer, accept_dualStack) {
	// Bound on the IPv6 wildcard address, IPv4 peers appear as v4-mapped addresses which must be
	// unmapped for the remote address
	TcpServer server(0, nullptr);
	int client = rawConnect(server.port());
	CHECK_GE(client, 0);
	auto transport = server.accept();
	CHECK(transport != nullptr);
	CHECK_EQ(transport->remoteAddress(), "127.0.0.1:" + std::to_string(localPort(client)));
	::close(client);
}

TEST(TcpServer, accept_multiple) {
	TcpServer server(0, "127.0.0.1");
	int a = rawConnect(server.port());
	int b = rawConnect(server.port());
	auto ta = server.accept();
	auto tb = server.accept();
	CHECK(ta && tb);
	CHECK_NE(ta->remoteAddress(), tb->remoteAddress());
	::close(a);
	::close(b);
}

TEST(TcpServer, close) {
	TcpServer server(0, "127.0.0.1");
	auto result = std::async(std::launch::async, [&]() { return server.accept(); });
	std::this_thread::sleep_for(20ms); // let accept() block in poll()
	server.close();
	CHECK(result.wait_for(2s) == std::future_status::ready);
	CHECK(result.get() == nullptr);

	// Idempotent, and accept() after close returns immediately
	CHECK_NOTHROW(server.close());
	CHECK(server.accept() == nullptr);
}

TEST(TcpServer, listen) {
	// listen() is called by the constructor: the server accepts connections right away
	TcpServer server(0, "127.0.0.1");
	int client = rawConnect(server.port());
	CHECK_GE(client, 0);
	::close(client);
}

#endif
