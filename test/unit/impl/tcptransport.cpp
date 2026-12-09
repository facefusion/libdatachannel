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
#include <mutex>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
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

// Reads exactly size bytes (or less on timeout)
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

void rawWrite(int sock, const string &data) {
	::send(sock, data.data(), data.size(), MSG_NOSIGNAL);
}

void rawReset(int sock) {
	struct linger lin = {1, 0};
	::setsockopt(sock, SOL_SOCKET, SO_LINGER, &lin, sizeof(lin));
	::close(sock); // sends a RST
}

message_ptr bytes(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size());
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

// Passive transport on an accepted socket, with the raw peer socket
struct PassivePair {
	PassivePair() {
		uint16_t port;
		int listener = rawListen(port);
		peer = rawConnect(port);
		int sock = rawAccept(listener);
		::close(listener);
		transport = std::make_shared<TcpTransport>(sock, [this](Transport::State s) { state = s; });
		transport->onRecv([this](message_ptr m) {
			std::lock_guard lock(mutex);
			if (m)
				received += str(m);
			else
				closed = true;
			++count;
		});
	}
	~PassivePair() {
		transport->onStateChange(nullptr);
		transport->onRecv(nullptr);
		transport->onBufferedAmount(nullptr);
		transport.reset();
		if (peer >= 0)
			::close(peer);
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	string data() {
		std::lock_guard lock(mutex);
		return received;
	}

	shared_ptr<TcpTransport> transport;
	int peer = -1;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	std::mutex mutex;
	string received;
	std::atomic<bool> closed = false;
	std::atomic<int> count = 0;
};

// Active transport connected to a raw listening socket
struct ActivePair {
	ActivePair() {
		listener = rawListen(port);
		transport = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(port),
		                                           [this](Transport::State s) { state = s; });
	}
	bool connect() {
		transport->start();
		peer = rawAccept(listener);
		return peer >= 0 && waitFor([&] { return state == Transport::State::Connected; });
	}
	~ActivePair() {
		transport->onStateChange(nullptr);
		transport->onRecv(nullptr);
		transport.reset();
		if (peer >= 0)
			::close(peer);
		::close(listener);
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	uint16_t port = 0;
	int listener = -1;
	int peer = -1;
	shared_ptr<TcpTransport> transport;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
};

} // namespace

TEST(TcpTransport, constructor) {
	TcpTransport transport("127.0.0.1", "8080", nullptr);
	CHECK(transport.isActive());
	CHECK(transport.state() == Transport::State::Disconnected);
	CHECK_EQ(transport.remoteAddress(), string("127.0.0.1:8080"));
}

TEST(TcpTransport, constructor_passive) {
	PassivePair pair;
	CHECK(!pair.transport->isActive());
	CHECK_EQ(pair.transport->remoteAddress().rfind("127.0.0.1:", 0), size_t(0));
	CHECK(pair.transport->state() == Transport::State::Disconnected);
}

TEST(TcpTransport, constructor_invalidSocket) {
	CHECK_THROWS_AS(TcpTransport(INVALID_SOCKET, nullptr), std::runtime_error);
}

TEST(TcpTransport, constructor_unconnectedSocket) {
	int sock = ::socket(AF_INET, SOCK_STREAM, 0);
	CHECK_THROWS_AS(TcpTransport(sock, nullptr), std::runtime_error); // getpeername fails
	::close(sock);
}

TEST(TcpTransport, constructor_unixSocket) {
	int fds[2];
	CHECK_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
	// glibc's getnameinfo() accepts AF_UNIX addresses, so the transport is created
	{
		TcpTransport transport(fds[0], nullptr);
		CHECK(!transport.isActive());
		CHECK(!transport.remoteAddress().empty());
	} // closes fds[0]
	::close(fds[1]);
}

TEST(TcpTransport, destructor) {
	auto pair = std::make_unique<PassivePair>();
	pair->transport->start();
	int peer = std::exchange(pair->peer, -1);
	pair.reset();
	// The socket is closed: the peer reads end of stream
	char c;
	struct pollfd pfd = {peer, POLLIN, 0};
	CHECK_EQ(::poll(&pfd, 1, 3000), 1);
	CHECK_EQ(::recv(peer, &c, 1, 0), ssize_t(0));
	::close(peer);
}

TEST(TcpTransport, onBufferedAmount) {
	PassivePair pair;
	std::atomic<size_t> maxAmount = 0, lastAmount = 0;
	pair.transport->onBufferedAmount([&](size_t amount) {
		lastAmount = amount;
		if (amount > maxAmount)
			maxAmount = amount;
	});
	pair.transport->start();

	// The peer does not read, so the socket buffers fill up and messages are queued
	const string chunk(64 * 1024, 'x');
	size_t total = 0;
	bool queued = false;
	for (int i = 0; i < 512 && !queued; ++i) {
		queued = !pair.transport->send(bytes(chunk));
		total += chunk.size();
	}
	CHECK(queued);
	CHECK_GT(maxAmount.load(), size_t(0));

	// Draining the peer flushes the queue and the amount goes back to 0
	size_t read = 0;
	while (read < total) {
		string part = rawRead(pair.peer, total - read);
		if (part.empty())
			break;
		read += part.size();
	}
	CHECK_EQ(read, total);
	CHECK(waitFor([&] { return lastAmount == 0; }));
}

TEST(TcpTransport, onBufferedAmount_callbackThrows) {
	PassivePair pair;
	pair.transport->onBufferedAmount([](size_t) { throw std::runtime_error("callback failure"); });
	pair.transport->start();
	const string chunk(64 * 1024, 'x');
	bool queued = false;
	for (int i = 0; i < 512 && !queued; ++i)
		CHECK_NOTHROW(queued = !pair.transport->send(bytes(chunk)));
	CHECK(queued);
}

TEST(TcpTransport, setConnectTimeout) {
	ActivePair pair;
	pair.transport->setConnectTimeout(2s);
	CHECK(pair.connect());
}

TEST(TcpTransport, setReadTimeout) {
	PassivePair pair;
	pair.transport->setReadTimeout(20ms);
	pair.transport->start();
	// An idle connection triggers empty messages
	CHECK(waitFor([&] { return pair.count >= 2; }));
	CHECK(pair.data().empty());
	CHECK(!pair.closed);
}

TEST(TcpTransport, start) {
	ActivePair pair;
	CHECK(pair.connect());
	CHECK(pair.transport->state() == Transport::State::Connected);
}

TEST(TcpTransport, start_passive) {
	PassivePair pair;
	pair.transport->start();
	CHECK(pair.state == Transport::State::Connected);
	rawWrite(pair.peer, "ping");
	CHECK(waitFor([&] { return pair.data() == "ping"; }));
}

TEST(TcpTransport, send) {
	PassivePair pair;
	pair.transport->start();
	CHECK(pair.transport->send(bytes("hello")));
	CHECK_EQ(rawRead(pair.peer, 5), string("hello"));
}

TEST(TcpTransport, send_notConnected) {
	TcpTransport transport("127.0.0.1", "1", nullptr);
	CHECK_THROWS_AS(transport.send(bytes("x")), std::runtime_error);
}

TEST(TcpTransport, send_emptyFlushes) {
	PassivePair pair;
	pair.transport->start();
	CHECK(pair.transport->send(nullptr));
	CHECK(pair.transport->send(make_message(0)));
}

TEST(TcpTransport, send_afterReset) {
	PassivePair pair;
	pair.transport->start();
	rawReset(std::exchange(pair.peer, -1));
	CHECK(waitFor([&] { return pair.closed.load(); }));
	CHECK(pair.state == Transport::State::Disconnected);
	CHECK_THROWS(pair.transport->send(bytes("x")));
}

TEST(TcpTransport, incoming) {
	PassivePair pair;
	pair.transport->incoming(nullptr); // ignored
	CHECK_EQ(pair.count.load(), 0);
	pair.transport->incoming(bytes("direct"));
	CHECK_EQ(pair.data(), string("direct"));
}

TEST(TcpTransport, outgoing) {
	PassivePair pair;
	pair.transport->start();
	CHECK(pair.transport->outgoing(bytes("raw")));
	CHECK_EQ(rawRead(pair.peer, 3), string("raw"));
}

TEST(TcpTransport, isActive) {
	ActivePair active;
	PassivePair passive;
	CHECK(active.transport->isActive());
	CHECK(!passive.transport->isActive());
}

TEST(TcpTransport, remoteAddress) {
	ActivePair pair;
	CHECK_EQ(pair.transport->remoteAddress(), "127.0.0.1:" + std::to_string(pair.port));
}

TEST(TcpTransport, connect) {
	ActivePair pair;
	pair.transport->start();
	// A second connection attempt while connecting is a logic error
	CHECK_THROWS_AS(pair.transport->start(), std::logic_error);
	pair.peer = rawAccept(pair.listener);
	CHECK(waitFor([&] { return pair.state == Transport::State::Connected; }));
}

TEST(TcpTransport, resolve) {
	// The service cannot be resolved (looked up locally, no network involved)
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	auto transport = std::make_shared<TcpTransport>("127.0.0.1", "no-such-service-name",
	                                                [&](Transport::State s) { state = s; });
	transport->start();
	CHECK(waitFor([&] { return state == Transport::State::Failed; }));
	transport->onStateChange(nullptr); // a pending task may still hold the transport
}

TEST(TcpTransport, attempt) {
	// Nothing listens on the port: every resolved address fails and the transport fails
	uint16_t port;
	int listener = rawListen(port);
	::close(listener);
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	auto transport = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(port),
	                                                [&](Transport::State s) { state = s; });
	transport->start();
	CHECK(waitFor([&] { return state == Transport::State::Failed; }));
	transport->onStateChange(nullptr); // a pending task may still hold the transport
}

TEST(TcpTransport, configureSocket) {
	PassivePair pair;
	// The socket was switched to non-blocking mode and Nagle was disabled: a small write is sent
	// immediately and recv on an empty socket does not block the poll thread
	pair.transport->start();
	CHECK(pair.transport->send(bytes("a")));
	CHECK_EQ(rawRead(pair.peer, 1), string("a"));
}

TEST(TcpTransport, setPoll) {
	PassivePair pair;
	pair.transport->start(); // polls for input
	rawWrite(pair.peer, "abc");
	CHECK(waitFor([&] { return pair.data() == "abc"; }));
	rawWrite(pair.peer, "def");
	CHECK(waitFor([&] { return pair.data() == "abcdef"; }));
}

TEST(TcpTransport, close) {
	PassivePair pair;
	pair.transport->start();
	::close(std::exchange(pair.peer, -1)); // clean close from the peer
	CHECK(waitFor([&] { return pair.closed.load(); }));
	CHECK(pair.state == Transport::State::Disconnected);
}

TEST(TcpTransport, trySendQueue) {
	PassivePair pair;
	pair.transport->start();
	// Order is preserved between queued and direct sends
	const string chunk(256 * 1024, 'q');
	string expected;
	for (int i = 0; i < 64; ++i) {
		string data = chunk;
		data[0] = char('A' + (i % 26));
		pair.transport->send(bytes(data));
		expected += data;
	}
	CHECK(rawRead(pair.peer, expected.size(), 5000) == expected);
}

TEST(TcpTransport, trySendMessage) {
	PassivePair pair;
	pair.transport->start();
	const string big(4 * 1024 * 1024, 'z'); // partially sent, the remainder is queued
	CHECK(!pair.transport->send(bytes(big)));
	CHECK(rawRead(pair.peer, big.size(), 5000) == big);
}

TEST(TcpTransport, updateBufferedAmount) {
	PassivePair pair;
	std::vector<size_t> amounts;
	std::mutex mutex;
	pair.transport->onBufferedAmount([&](size_t amount) {
		std::lock_guard lock(mutex);
		amounts.push_back(amount);
	});
	pair.transport->start();
	const string big(4 * 1024 * 1024, 'z');
	pair.transport->send(bytes(big));
	{
		std::lock_guard lock(mutex);
		CHECK(!amounts.empty());
		CHECK_LE(amounts.front(), big.size());
		CHECK_GT(amounts.front(), size_t(0));
	}
	rawRead(pair.peer, big.size(), 5000);
	CHECK(waitFor([&] {
		std::lock_guard lock(mutex);
		return amounts.back() == 0;
	}));
}

TEST(TcpTransport, triggerBufferedAmount) {
	PassivePair pair;
	std::atomic<int> calls = 0;
	pair.transport->onBufferedAmount([&](size_t) { ++calls; });
	pair.transport->start();
	pair.transport->send(bytes(string(4 * 1024 * 1024, 'z')));
	CHECK_GT(calls.load(), 0);
	rawRead(pair.peer, 4 * 1024 * 1024, 5000);
}

TEST(TcpTransport, process) {
	PassivePair pair;
	pair.transport->start();
	// Data larger than the internal 4096-byte buffer is delivered completely
	const string data(20000, 'p');
	rawWrite(pair.peer, data);
	CHECK(waitFor([&] { return pair.data().size() == data.size(); }));
	CHECK(pair.data() == data);
}

TEST(TcpTransport, process_peerReset) {
	PassivePair pair;
	pair.transport->start();
	rawReset(std::exchange(pair.peer, -1));
	CHECK(waitFor([&] { return pair.closed.load(); }));
}

TEST(TcpTransport, processConnect) {
	ActivePair pair;
	CHECK(pair.connect());
	rawWrite(pair.peer, "welcome");
	std::mutex mutex;
	string received;
	pair.transport->onRecv([&](message_ptr m) {
		std::lock_guard lock(mutex);
		if (m)
			received += str(m);
	});
	CHECK(waitFor([&] {
		std::lock_guard lock(mutex);
		return received == "welcome";
	}));
}

TEST(TcpTransport, processConnect_timeout) {
	ActivePair pair;
	// The listener accepts in the kernel even if accept() is never called, so the connection
	// succeeds within the timeout
	pair.transport->setConnectTimeout(1ms);
	pair.transport->start();
	CHECK(waitFor([&] {
		return pair.state == Transport::State::Connected || pair.state == Transport::State::Failed;
	}));
}

#endif
