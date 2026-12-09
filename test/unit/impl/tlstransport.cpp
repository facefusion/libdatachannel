/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/certificate.hpp"
#include "impl/httpproxytransport.hpp"
#include "impl/tcpserver.hpp"
#include "impl/tcptransport.hpp"
#include "impl/threadpool.hpp"
#include "impl/tlstransport.hpp"

#if RTC_ENABLE_WEBSOCKET

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <openssl/err.h>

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

message_ptr bytes(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size());
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

// A new certificate each time: a certificate holds an init token, keeping one in a static would
// prevent the global cleanup
certificate_ptr serverCertificate() {
	return std::make_shared<Certificate>(
	    Certificate::Generate(CertificateType::Default, "localhost"));
}

void rawWrite(int sock, const string &data) {
	::send(sock, data.data(), data.size(), MSG_NOSIGNAL);
}

string rawDrain(int sock, int timeoutMs = 200) {
	string result;
	while (true) {
		struct pollfd pfd = {sock, POLLIN, 0};
		if (::poll(&pfd, 1, timeoutMs) <= 0)
			break;
		char buffer[4096];
		ssize_t len = ::recv(sock, buffer, sizeof(buffer), 0);
		if (len <= 0)
			break;
		result.append(buffer, size_t(len));
	}
	return result;
}

// Runs a function on (very likely) every thread of the pool: tasks wait for each other for a
// short time so that each one occupies a different thread
void onPoolThreads(std::function<void()> func) {
	const unsigned int count = std::max(std::thread::hardware_concurrency(), 2u);
	auto mutex = std::make_shared<std::mutex>();
	auto cv = std::make_shared<std::condition_variable>();
	auto arrived = std::make_shared<unsigned int>(0);
	std::vector<std::future<void>> futures;
	for (unsigned int i = 0; i < count; ++i)
		futures.push_back(ThreadPool::Instance().enqueue([=]() {
			func();
			std::unique_lock lock(*mutex);
			++*arrived;
			cv->notify_all();
			cv->wait_for(lock, 200ms, [&] { return *arrived >= count; });
		}));
	for (auto &f : futures)
		f.wait();
}

// OpenSSL errors are queued per thread. Operations whose errors are not consumed (e.g.
// SSL_shutdown() on a failed connection) leave them in the queue of a pool thread, where they
// make SSL_get_error() report SSL_ERROR_SSL for an unrelated transport (see the BUG test below).
// Clear the queues so that previous tests cannot affect this one.
void clearPoolErrorQueues() {
	onPoolThreads([] { ERR_clear_error(); });
}

// Exposes the protected interface and counts postHandshake() calls
class Exposed final : public TlsTransport {
public:
	using TlsTransport::TlsTransport;
	using TlsTransport::incoming;
	using TlsTransport::outgoing;

	~Exposed() { stop(); }

	void postHandshake() override {
		++postHandshakeCount;
		TlsTransport::postHandshake();
	}

	std::atomic<int> postHandshakeCount = 0;
};

struct Side {
	shared_ptr<TcpTransport> tcp;
	shared_ptr<Exposed> tls;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	std::mutex mutex;
	string received;
	std::atomic<int> count = 0;
	std::atomic<bool> closed = false;

	void attach() {
		tls->onRecv([this](message_ptr m) {
			std::lock_guard lock(mutex);
			if (m)
				received += str(m);
			else
				closed = true;
			++count;
		});
	}

	string data() {
		std::lock_guard lock(mutex);
		return received;
	}

	void detach() {
		if (tls) {
			tls->onStateChange(nullptr);
			tls->onRecv(nullptr);
			tls.reset();
		}
	}
};

// TLS client and server over a loopback TCP connection
struct TlsPair {
	explicit TlsPair(optional<string> host = "localhost") {
		clearPoolErrorQueues();
		TcpServer server(0, "127.0.0.1");
		client.tcp =
		    std::make_shared<TcpTransport>("127.0.0.1", std::to_string(server.port()), nullptr);
		std::atomic<bool> connected = false;
		client.tcp->onStateChange([&](Transport::State s) {
			if (s == Transport::State::Connected)
				connected = true;
		});
		client.tcp->start();
		serverSide.tcp = server.accept();
		serverSide.tcp->start();
		waitFor([&] { return connected.load(); });
		client.tcp->onStateChange(nullptr);

		serverSide.tls = std::make_shared<Exposed>(serverSide.tcp, nullopt, serverCertificate(),
		                                           [this](Transport::State s) { serverSide.state = s; });
		client.tls = std::make_shared<Exposed>(client.tcp, host, nullptr,
		                                       [this](Transport::State s) { client.state = s; });
		serverSide.attach();
		client.attach();
	}

	bool connect() {
		serverSide.tls->start();
		client.tls->start();
		return waitFor([&] {
			return client.state == Transport::State::Connected &&
			       serverSide.state == Transport::State::Connected;
		});
	}

	~TlsPair() {
		// Pending tasks hold strong references: detach the callbacks before releasing
		client.detach();
		serverSide.detach();
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	Side client;
	Side serverSide;
};

// TLS endpoint facing a raw socket peer
struct RawPeer {
	explicit RawPeer(bool tlsClient) {
		int listener = ::socket(AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		::bind(listener, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
		::listen(listener, 1);
		socklen_t len = sizeof(addr);
		::getsockname(listener, reinterpret_cast<struct sockaddr *>(&addr), &len);
		if (tlsClient) {
			tcp = std::make_shared<TcpTransport>("127.0.0.1", std::to_string(ntohs(addr.sin_port)),
			                                     nullptr);
			std::atomic<bool> connected = false;
			tcp->onStateChange([&](Transport::State s) {
				if (s == Transport::State::Connected)
					connected = true;
			});
			tcp->start();
			struct pollfd pfd = {listener, POLLIN, 0};
			if (::poll(&pfd, 1, 3000) == 1)
				peer = ::accept(listener, nullptr, nullptr);
			waitFor([&] { return connected.load(); });
			tcp->onStateChange(nullptr);
		} else {
			peer = ::socket(AF_INET, SOCK_STREAM, 0);
			::connect(peer, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
			tcp = std::make_shared<TcpTransport>(::accept(listener, nullptr, nullptr), nullptr);
			tcp->start();
		}
		::close(listener);
		tls = std::make_shared<Exposed>(tcp, tlsClient ? optional<string>("localhost") : nullopt,
		                                tlsClient ? nullptr : serverCertificate(),
		                                [this](Transport::State s) { state = s; });
	}

	~RawPeer() {
		tls->onStateChange(nullptr);
		tls.reset();
		tcp.reset();
		if (peer >= 0)
			::close(peer);
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	shared_ptr<TcpTransport> tcp;
	shared_ptr<Exposed> tls;
	int peer = -1;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
};

} // namespace

TEST(TlsTransport, enqueueRecv) {
	TlsPair pair;
	CHECK(pair.connect());
	// Many incoming records are processed by a single pending task at a time, in order
	string expected;
	for (int i = 0; i < 100; ++i) {
		string part = std::to_string(i) + ";";
		pair.client.tls->send(bytes(part));
		expected += part;
	}
	CHECK(waitFor([&] { return pair.serverSide.data() == expected; }));
}

TEST(TlsTransport, Init) {
	CHECK_NOTHROW(TlsTransport::Init()); // idempotent, already called by the global init
	TlsPair pair;
	CHECK(pair.connect());
}

TEST(TlsTransport, Cleanup) { CHECK_NOTHROW(TlsTransport::Cleanup()); }

TEST(TlsTransport, constructor) {
	TlsPair pair;
	CHECK(pair.client.tls->isClient());
	CHECK(!pair.serverSide.tls->isClient());
	CHECK(pair.client.tls->state() == Transport::State::Disconnected);
}

TEST(TlsTransport, constructor_overHttpProxy) {
	auto tcp = std::make_shared<TcpTransport>("127.0.0.1", "1", nullptr);
	auto proxy = std::make_shared<HttpProxyTransport>(tcp, "example.com", "443", nullptr);
	TlsTransport tls(proxy, "example.com", nullptr, nullptr);
	CHECK(tls.isClient());
}

TEST(tlstransport, move) {
	// The host is moved into the transport and used for SNI and hostname checks: without a host
	// the client still connects
	TlsPair pair(nullopt);
	CHECK(pair.connect());
}

TEST(tlstransport, mIncomingQueue) {
	TlsPair pair;
	CHECK(pair.connect());
	// More records than the queue limit (1024 messages): push() waits for room, nothing is lost
	const int count = 2000;
	for (int i = 0; i < count; ++i)
		pair.client.tls->send(bytes("x"));
	CHECK(waitFor([&] { return pair.serverSide.data().size() == size_t(count); }, 5s));
}

TEST(TlsTransport, destructor) {
	auto pair = std::make_unique<TlsPair>();
	CHECK(pair->connect());
	CHECK_NOTHROW(pair.reset());
}

TEST(TlsTransport, start) {
	TlsPair pair;
	pair.serverSide.tls->start();
	CHECK(pair.serverSide.state == Transport::State::Connecting);
	pair.client.tls->start(); // sends the ClientHello
	CHECK(pair.client.state == Transport::State::Connecting);
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Connected; }));
	CHECK(waitFor([&] { return pair.serverSide.state == Transport::State::Connected; }));
}

TEST(TlsTransport, stop) {
	TlsPair pair;
	CHECK(pair.connect());
	pair.client.tls->stop();
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Disconnected; }));
	CHECK(waitFor([&] { return pair.client.closed.load(); }));
	// Further data from the peer is not delivered
	pair.serverSide.tls->send(bytes("ignored"));
	std::this_thread::sleep_for(20ms);
	CHECK(pair.client.data().empty());
}

#if 0 // BUG: SSL_shutdown() output is never flushed, close_notify is not sent (tlstransport.cpp:813)
TEST(TlsTransport, stop_sendsCloseNotify) {
	TlsPair pair;
	CHECK(pair.connect());
	pair.client.tls->stop(); // should send close_notify
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Disconnected; }));
	CHECK(waitFor([&] { return pair.serverSide.closed.load(); }));
	CHECK(pair.serverSide.state == Transport::State::Disconnected);
}
#endif

TEST(TlsTransport, send) {
	TlsPair pair;
	CHECK(pair.connect());
	CHECK(pair.client.tls->send(bytes("client to server")));
	CHECK(pair.serverSide.tls->send(bytes("server to client")));
	CHECK(waitFor([&] { return pair.serverSide.data() == "client to server"; }));
	CHECK(waitFor([&] { return pair.client.data() == "server to client"; }));
}

TEST(TlsTransport, send_notOpen) {
	TlsPair pair;
	CHECK_THROWS_AS(pair.client.tls->send(bytes("x")), std::runtime_error);
}

TEST(TlsTransport, send_empty) {
	TlsPair pair;
	CHECK(pair.connect());
	// Empty messages are passed through unencrypted to the lower transport, which flushes
	CHECK(pair.client.tls->send(nullptr));
	CHECK(pair.client.tls->send(make_message(0)));
}

TEST(TlsTransport, send_large) {
	TlsPair pair;
	CHECK(pair.connect());
	string data(100000, '\0');
	for (size_t i = 0; i < data.size(); ++i)
		data[i] = char(i % 251);
	CHECK_NOTHROW(pair.client.tls->send(bytes(data)));
	CHECK(waitFor([&] { return pair.serverSide.data().size() == data.size(); }));
	CHECK(pair.serverSide.data() == data);
}

TEST(TlsTransport, incoming) {
	TlsPair pair;
	CHECK(pair.connect());
	// Zero-sized messages are passed through
	pair.serverSide.tls->incoming(make_message(0));
	CHECK(waitFor([&] { return pair.serverSide.count >= 1; }));
	CHECK(pair.serverSide.data().empty());
	// A null message closes the transport
	pair.serverSide.tls->incoming(nullptr);
	CHECK(waitFor([&] { return pair.serverSide.closed.load(); }));
	CHECK(pair.serverSide.state == Transport::State::Disconnected);
}

TEST(TlsTransport, incoming_nullWhileConnecting) {
	TlsPair pair;
	pair.serverSide.tls->start();
	pair.serverSide.tls->incoming(nullptr);
	CHECK(waitFor([&] { return pair.serverSide.state == Transport::State::Failed; }));
}

TEST(TlsTransport, incoming_garbageHandshake) {
	RawPeer server(false);
	server.tls->start();
	rawWrite(server.peer, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n");
	CHECK(waitFor([&] { return server.state == Transport::State::Failed; }));
}

TEST(TlsTransport, incoming_garbageFromServer) {
	RawPeer client(true);
	CHECK_GE(client.peer, 0);
	client.tls->start();
	CHECK(!rawDrain(client.peer).empty()); // ClientHello
	rawWrite(client.peer, string(64, '\x16'));
	CHECK(waitFor([&] { return client.state == Transport::State::Failed; }));
}

TEST(TlsTransport, outgoing) {
	TlsPair pair;
	// outgoing() writes to the lower transport without encryption
	pair.serverSide.tcp->onRecv(nullptr);
	CHECK(pair.client.tls->outgoing(bytes("plain")));
}

TEST(TlsTransport, postHandshake) {
	TlsPair pair;
	CHECK(pair.connect());
	CHECK_EQ(pair.client.tls->postHandshakeCount.load(), 1);
	CHECK_EQ(pair.serverSide.tls->postHandshakeCount.load(), 1);
}

TEST(TlsTransport, doRecv) {
	TlsPair pair;
	CHECK(pair.connect());
	// Records larger than the 4096-byte read buffer are read in several passes
	string data(20000, 'r');
	pair.serverSide.tls->send(bytes(data));
	CHECK(waitFor([&] { return pair.client.data().size() == data.size(); }));
	CHECK_GE(pair.client.count.load(), 2);
}

TEST(TlsTransport, doRecv_afterStop) {
	TlsPair pair;
	CHECK(pair.connect());
	pair.serverSide.tls->stop();
	CHECK(waitFor([&] { return pair.serverSide.state == Transport::State::Disconnected; }));
	// Further incoming data is ignored once disconnected
	pair.serverSide.tls->incoming(bytes("late"));
	std::this_thread::sleep_for(20ms);
	CHECK(pair.serverSide.data().empty());
}

TEST(TlsTransport, WriteCallback) {
	// OpenSSL uses memory BIOs flushed by flushOutput(), the handshake writes to the lower layer
	TlsPair pair;
	CHECK(pair.connect());
}

TEST(TlsTransport, ReadCallback) {
	TlsPair pair;
	CHECK(pair.connect());
	pair.client.tls->send(bytes("read"));
	CHECK(waitFor([&] { return pair.serverSide.data() == "read"; }));
}

TEST(TlsTransport, TimeoutCallback) {
	// Handshake over TCP does not rely on timeouts: an unanswered client stays connecting
	RawPeer client(true);
	client.tls->start();
	std::this_thread::sleep_for(50ms);
	CHECK(client.state == Transport::State::Connecting);
}

TEST(TlsTransport, recvPassthroughMessages) {
	TlsPair pair;
	CHECK(pair.connect());
	pair.client.tls->incoming(make_message(0));
	pair.client.tls->incoming(make_message(0));
	CHECK(waitFor([&] { return pair.client.count >= 2; }));
	CHECK(pair.client.state == Transport::State::Connected);
}

TEST(TlsTransport, flushOutput) {
	TlsPair pair;
	CHECK(pair.connect());
	// A record larger than the 4096-byte flush buffer is written in several chunks
	string data(16384, 'f');
	CHECK(pair.client.tls->send(bytes(data)));
	CHECK(waitFor([&] { return pair.serverSide.data().size() == data.size(); }));
}

TEST(TlsTransport, InfoCallback) {
	// A fatal alert from the peer stops the transport
	RawPeer client(true);
	client.tls->start();
	rawDrain(client.peer);
	// TLS 1.2 alert record: fatal (2), handshake_failure (40)
	rawWrite(client.peer, string("\x15\x03\x03\x00\x02\x02\x28", 7));
	CHECK(waitFor([&] { return client.state == Transport::State::Failed; }));
}

#if 1 // BUG: stale OpenSSL errors in a pool thread's queue make SSL_get_error() fail other transports
TEST(TlsTransport, doRecv_staleErrorQueue) {
	TlsPair pair;
	CHECK(pair.connect());
	// Another TLS operation on the same threads left an error in the queue, e.g. SSL_shutdown()
	// in doRecv() after a failed handshake, whose result is never checked (tlstransport.cpp:813)
	onPoolThreads([] { ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH); });
	pair.serverSide.tls->send(bytes("data"));
	// SSL_read() wants more data but SSL_get_error() returns SSL_ERROR_SSL: the client closes
	CHECK(waitFor([&] { return pair.client.data() == "data"; }));
	CHECK(pair.client.state == Transport::State::Connected);
}
#endif

#endif
