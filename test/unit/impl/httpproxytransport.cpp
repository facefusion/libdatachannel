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

string rawRead(int sock, size_t size, int timeoutMs = 3000) {
	string result;
	while (result.size() < size) {
		struct pollfd pfd = {sock, POLLIN, 0};
		if (::poll(&pfd, 1, timeoutMs) <= 0)
			break;
		char buffer[4096];
		ssize_t len = ::recv(sock, buffer, std::min(sizeof(buffer), size - result.size()), 0);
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

void rawWrite(int sock, const string &data) {
	::send(sock, data.data(), data.size(), MSG_NOSIGNAL);
}

message_ptr bytes(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size());
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

// HTTP proxy transport over a TCP connection to a raw "proxy" socket
struct Proxied {
	Proxied() {
		uint16_t port;
		listener = rawListen(port);
		tcp = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(port), nullptr);
		std::atomic<bool> connected = false;
		tcp->onStateChange([&](Transport::State s) {
			if (s == Transport::State::Connected)
				connected = true;
		});
		tcp->start();
		peer = rawAccept(listener);
		waitFor([&] { return connected.load(); });
		tcp->onStateChange(nullptr);

		proxy = std::make_shared<HttpProxyTransport>(tcp, "example.com", "443",
		                                             [this](Transport::State s) { state = s; });
		proxy->onRecv([this](message_ptr m) {
			std::lock_guard lock(mutex);
			if (m)
				received += str(m);
			else
				closed = true;
		});
	}

	~Proxied() {
		proxy->onStateChange(nullptr);
		proxy->onRecv(nullptr);
		proxy.reset();
		tcp.reset();
		if (peer >= 0)
			::close(peer);
		::close(listener);
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	string data() {
		std::lock_guard lock(mutex);
		return received;
	}

	int listener = -1;
	int peer = -1;
	shared_ptr<TcpTransport> tcp;
	shared_ptr<HttpProxyTransport> proxy;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	std::mutex mutex;
	string received;
	std::atomic<bool> closed = false;
};

} // namespace

TEST(HttpProxyTransport, constructor) {
	Proxied p;
	CHECK(p.proxy->state() == Transport::State::Disconnected);
	CHECK(p.proxy->isActive());
}

TEST(HttpProxyTransport, constructor_passiveLower) {
	uint16_t port;
	int listener = rawListen(port);
	int client = ::socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	::connect(client, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
	auto passive = std::make_shared<TcpTransport>(rawAccept(listener), nullptr);
	CHECK_THROWS_AS(HttpProxyTransport(passive, "example.com", "80", nullptr), std::logic_error);
	::close(client);
	::close(listener);
}

TEST(HttpProxyTransport, destructor) {
	auto p = std::make_unique<Proxied>();
	p->proxy->start();
	CHECK_NOTHROW(p.reset());
}

TEST(HttpProxyTransport, start) {
	Proxied p;
	p.proxy->start();
	CHECK(p.state == Transport::State::Connecting);
	CHECK_EQ(rawReadHttp(p.peer),
	         string("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com\r\n\r\n"));
}

TEST(HttpProxyTransport, stop) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	rawWrite(p.peer, "HTTP/1.1 200 OK\r\n\r\n");
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
	p.proxy->stop();
	rawWrite(p.peer, "after stop");
	std::this_thread::sleep_for(50ms);
	CHECK(p.data().empty()); // unregistered from the lower transport
}

TEST(HttpProxyTransport, send) {
	Proxied p;
	CHECK_THROWS_AS(p.proxy->send(bytes("x")), std::runtime_error); // not connected

	p.proxy->start();
	rawReadHttp(p.peer);
	rawWrite(p.peer, "HTTP/1.1 200 Connection established\r\n\r\n");
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
	CHECK(p.proxy->send(bytes("tunneled")));
	CHECK_EQ(rawRead(p.peer, 8), string("tunneled"));
}

TEST(HttpProxyTransport, isActive) {
	Proxied p;
	CHECK(p.proxy->isActive());
}

TEST(HttpProxyTransport, incoming) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	// Data following the response in the same read is passed through
	rawWrite(p.peer, "HTTP/1.1 200 OK\r\nProxy-Agent: test\r\n\r\nearly");
	CHECK(waitFor([&] { return p.data() == "early"; }));
	CHECK(p.state == Transport::State::Connected);
	rawWrite(p.peer, " late");
	CHECK(waitFor([&] { return p.data() == "early late"; }));
}

TEST(HttpProxyTransport, incoming_splitResponse) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	const string response = "HTTP/1.1 200 OK\r\n\r\n";
	for (char c : response) {
		rawWrite(p.peer, string(1, c));
		std::this_thread::sleep_for(1ms);
	}
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
}

TEST(HttpProxyTransport, incoming_peerClosed) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	rawWrite(p.peer, "HTTP/1.1 200 OK\r\n\r\n");
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
	::close(std::exchange(p.peer, -1));
	CHECK(waitFor([&] { return p.closed.load(); }));
	CHECK(p.state == Transport::State::Disconnected);
}

TEST(HttpProxyTransport, incoming_peerClosedWhileConnecting) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	::close(std::exchange(p.peer, -1));
	CHECK(waitFor([&] { return p.state == Transport::State::Failed; }));
	CHECK(!p.closed);
}

TEST(HttpProxyTransport, incoming_unterminatedResponseIsBuffered) {
	// Without the empty line, the response is buffered without any limit
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	rawWrite(p.peer, "HTTP/1.1 200 OK\r\n");
	const string header = "X-Filler: " + string(1000, 'f') + "\r\n";
	for (int i = 0; i < 256; ++i)
		rawWrite(p.peer, header);
	std::this_thread::sleep_for(50ms);
	CHECK(p.state == Transport::State::Connecting);
	rawWrite(p.peer, "\r\n");
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
}

TEST(HttpProxyTransport, sendHttpRequest) {
	Proxied p;
	p.proxy->start(); // the request is sent on start
	string request = rawReadHttp(p.peer);
	CHECK_EQ(request.rfind("CONNECT ", 0), size_t(0));
	CHECK_EQ(request.size(), request.find("\r\n\r\n") + 4); // nothing else
}

TEST(HttpProxyTransport, generateHttpRequest) {
	Proxied p;
	p.proxy->start();
	string request = rawReadHttp(p.peer);
	CHECK(request.find(" example.com:443 ") != string::npos);
	CHECK(request.find("\r\nHost: example.com\r\n") != string::npos);
}

TEST(HttpProxyTransport, parseHttpResponse) {
	for (const string response :
	     {"HTTP/1.1 407 Proxy Authentication Required\r\n\r\n", "HTTP/1.0 403\r\n\r\n",
	      "garbage\r\n\r\n", "\r\n", "HTTP/1.1 2000 OK\r\n\r\n"}) {
		Proxied p;
		p.proxy->start();
		rawReadHttp(p.peer);
		rawWrite(p.peer, response);
		CHECK(waitFor([&] { return p.state == Transport::State::Failed; }));
	}
}

TEST(HttpProxyTransport, parseHttpResponse_lfOnly) {
	Proxied p;
	p.proxy->start();
	rawReadHttp(p.peer);
	rawWrite(p.peer, "HTTP/1.0 200 OK\n\n");
	CHECK(waitFor([&] { return p.state == Transport::State::Connected; }));
}

#endif
