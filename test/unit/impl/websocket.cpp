/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/websocketserver.hpp"

#include "impl/certificate.hpp"
#include "impl/internals.hpp"
#include "impl/websocket.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#if RTC_ENABLE_WEBSOCKET && !defined(_WIN32)

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace rtc;
using namespace std::chrono_literals;

using ImplWebSocket = impl::WebSocket;
using State = rtc::WebSocket::State;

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

shared_ptr<ImplWebSocket> makeSocket(rtc::WebSocket::Configuration config = {}) {
	return std::make_shared<ImplWebSocket>(std::move(config));
}

message_ptr text(string s) { return make_message(message_variant(std::move(s))); }

string asString(optional<message_variant> m) { return m ? std::get<string>(*m) : string("<none>"); }

// Echo server on loopback
struct Server {
	std::mutex mutex;
	std::vector<shared_ptr<rtc::WebSocket>> clients;
	rtc::WebSocketServer server;

	explicit Server(rtc::WebSocketServer::Configuration config = {})
	    : server(prepare(std::move(config))) {
		server.onClient([this](shared_ptr<rtc::WebSocket> ws) {
			weak_ptr<rtc::WebSocket> weak = ws;
			ws->onMessage([weak](message_variant m) {
				if (auto locked = weak.lock())
					if (locked->isOpen())
						locked->send(std::move(m));
			});
			std::lock_guard lock(mutex);
			clients.push_back(std::move(ws));
		});
	}

	~Server() {
		server.stop();
		std::lock_guard lock(mutex);
		for (auto &c : clients)
			c->resetCallbacks();
	}

	static rtc::WebSocketServer::Configuration prepare(rtc::WebSocketServer::Configuration c) {
		c.port = 0;
		c.bindAddress = "127.0.0.1";
		return c;
	}

	uint16_t port() { return server.port(); }
	string url(const string &path = "/") {
		return "ws://127.0.0.1:" + std::to_string(port()) + path;
	}
};

int listenLoopback(uint16_t &port) {
	int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
	::listen(fd, 8);
	socklen_t len = sizeof(addr);
	::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
	port = ntohs(addr.sin_port);
	return fd;
}

int connectLoopback(uint16_t port) {
	int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in addr = {};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(port);
	if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
		::close(fd);
		return -1;
	}
	return fd;
}

// Minimal HTTP CONNECT proxy for one connection, relaying to a loopback port
struct HttpProxy {
	uint16_t port = 0;
	int listenFd = -1;
	std::atomic<bool> stopping = false;
	std::mutex mutex;
	string request;
	string response;
	std::thread thread;

	explicit HttpProxy(string reply = "HTTP/1.1 200 Connection established\r\n\r\n")
	    : response(std::move(reply)) {
		listenFd = listenLoopback(port);
		thread = std::thread([this]() { run(); });
	}

	~HttpProxy() {
		stopping = true;
		::shutdown(listenFd, SHUT_RDWR);
		thread.join();
		::close(listenFd);
	}

	string receivedRequest() {
		std::lock_guard lock(mutex);
		return request;
	}

	void run() {
		pollfd pfd = {listenFd, POLLIN, 0};
		while (!stopping && ::poll(&pfd, 1, 20) == 0) {
		}
		if (stopping)
			return;
		int client = ::accept(listenFd, nullptr, nullptr);
		if (client < 0)
			return;

		string header;
		char c;
		while (header.find("\r\n\r\n") == string::npos && ::recv(client, &c, 1, 0) == 1)
			header += c;
		{
			std::lock_guard lock(mutex);
			request = header;
		}
		if (response.empty()) { // hang up without answering
			::close(client);
			return;
		}
		::send(client, response.data(), response.size(), MSG_NOSIGNAL);

		int target = -1;
		auto pos = header.find(':', header.find(' ') + 1);
		if (response.find(" 200 ") != string::npos && pos != string::npos)
			target = connectLoopback(uint16_t(std::stoi(header.substr(pos + 1))));

		if (target >= 0) {
			pollfd fds[2] = {{client, POLLIN, 0}, {target, POLLIN, 0}};
			char buffer[16384];
			while (!stopping) {
				if (::poll(fds, 2, 20) <= 0)
					continue;
				bool done = false;
				for (int i = 0; i < 2; ++i) {
					if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
						auto n = ::recv(fds[i].fd, buffer, sizeof(buffer), 0);
						if (n <= 0 || ::send(fds[1 - i].fd, buffer, size_t(n), MSG_NOSIGNAL) < 0)
							done = true;
					}
				}
				if (done)
					break;
			}
			::close(target);
		} else {
			while (!stopping)
				std::this_thread::sleep_for(5ms);
		}
		::close(client);
	}
};

// TCP server on loopback answering one connection with a fixed reply
struct RawServer {
	uint16_t port = 0;
	int listenFd = -1;
	std::atomic<bool> stopping = false;
	string reply;
	std::thread thread;

	explicit RawServer(string r) : reply(std::move(r)) {
		listenFd = listenLoopback(port);
		thread = std::thread([this]() {
			pollfd pfd = {listenFd, POLLIN, 0};
			while (!stopping && ::poll(&pfd, 1, 20) == 0) {
			}
			if (stopping)
				return;
			int client = ::accept(listenFd, nullptr, nullptr);
			if (client < 0)
				return;
			char buffer[4096];
			::recv(client, buffer, sizeof(buffer), 0); // the handshake request
			::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
			while (!stopping)
				std::this_thread::sleep_for(5ms);
			::close(client);
		});
	}

	~RawServer() {
		stopping = true;
		thread.join();
		::close(listenFd);
	}
};

} // namespace

TEST(WebSocket, constructor) {
	auto ws = makeSocket();
	CHECK(ws->state == State::Closed);
	CHECK(ws->isClosed());
	CHECK(!ws->isOpen());
	CHECK_EQ(ws->maxMessageSize(), DEFAULT_WS_MAX_MESSAGE_SIZE);
}

TEST(WebSocket, constructor_certificate) {
	auto certificate = std::make_shared<impl::Certificate>(
	    impl::Certificate::Generate(CertificateType::Default, "localhost"));
	auto ws = std::make_shared<ImplWebSocket>(nullopt, certificate);
	CHECK(ws->isClosed());
	CHECK_EQ(ws->config.maxMessageSize, optional<size_t>());
}

TEST(WebSocket, constructor_invalidConfiguration) {
	rtc::WebSocket::Configuration onlyKey;
	onlyKey.keyPemFile = "/nonexistent/key.pem";
	CHECK_THROWS_AS(makeSocket(onlyKey), std::invalid_argument);

	rtc::WebSocket::Configuration socks;
	socks.proxyServer = ProxyServer(ProxyServer::Type::Socks5, "127.0.0.1", 1080);
	CHECK_THROWS_AS(makeSocket(socks), std::invalid_argument);

	// HTTP proxy authentication is unsupported but only warned about
	rtc::WebSocket::Configuration authProxy;
	authProxy.proxyServer =
	    ProxyServer(ProxyServer::Type::Http, "127.0.0.1", 3128, "user", "password");
	CHECK_NOTHROW(makeSocket(authProxy));
}

TEST(WebSocket, destructor) {
	auto ws = makeSocket();
	ws.reset(); // nothing to close
	CHECK(!ws);
}

TEST(WebSocket, open) {
	Server server;
	auto ws = makeSocket();
	int opened = 0;
	ws->openCallback = [&]() { ++opened; };
	ws->open(server.url("/x?y=z"), {});
	CHECK(ws->state == State::Connecting || ws->state == State::Open);
	CHECK(ws->getWsHandshake());
	CHECK_EQ(ws->getWsHandshake()->path(), string("/x?y=z"));
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK_EQ(opened, 1);
	ws->remoteClose();
}

TEST(WebSocket, open_errors) {
	auto ws = makeSocket();
	CHECK_THROWS_AS(ws->open("not a url at all ws://", {}), std::invalid_argument);
	CHECK_THROWS_AS(ws->open("wss2://host/", {}), std::invalid_argument);
	CHECK_THROWS_AS(ws->open("ws://:80/", {}), std::invalid_argument);
	ws->state = State::Open;
	CHECK_THROWS_AS(ws->open("ws://127.0.0.1/", {}), std::logic_error);
	ws->state = State::Closed;
}

TEST(WebSocket, open_defaultPort) {
	rtc::WebSocket::Configuration config;
	config.connectionTimeout = 500ms; // in case something listens on port 80
	auto ws = makeSocket(config);
	ws->open("ws://127.0.0.1/", {});
	CHECK_EQ(ws->getTcpTransport()->remoteAddress(), string("127.0.0.1:80"));
	CHECK_EQ(ws->getWsHandshake()->host(), string("127.0.0.1"));
	CHECK(waitFor([&]() { return ws->isClosed(); }));
}

TEST(WebSocket, open_ipv6Literal) {
	auto ws = makeSocket();
	std::atomic<int> closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	// Nothing listens on this port: the connection fails, but the URL is accepted
	ws->open("ws://[::1]:1/", {});
	CHECK(ws->getWsHandshake());
	CHECK(waitFor([&]() { return closed == 1; }));
}

TEST(WebSocket, close) {
	Server server;
	auto ws = makeSocket();
	std::atomic<int> closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->open(server.url(), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	ws->close();
	CHECK(ws->state == State::Closing || ws->state == State::Closed);
	CHECK(waitFor([&]() { return ws->isClosed() && closed == 1; }));
	ws->close(); // no-op when closed
	CHECK_EQ(closed.load(), 1);
}

TEST(WebSocket, close_withoutTransport) {
	auto ws = makeSocket();
	int closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->changeState(State::Connecting);
	ws->close(); // no WS transport yet: closes directly
	CHECK(ws->isClosed());
	CHECK_EQ(closed, 1);
}

TEST(WebSocket, remoteClose) {
	Server server;
	auto ws = makeSocket();
	int closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->open(server.url(), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	ws->remoteClose();
	CHECK(ws->isClosed());
	CHECK_EQ(closed, 1);
	CHECK(!ws->getTcpTransport());
	CHECK(!ws->getWsTransport());
	ws->remoteClose();
	CHECK_EQ(closed, 1);
}

TEST(WebSocket, isOpen) {
	auto ws = makeSocket();
	CHECK(!ws->isOpen());
	ws->changeState(State::Open);
	CHECK(ws->isOpen());
	ws->changeState(State::Closing);
	CHECK(!ws->isOpen());
}

TEST(WebSocket, isClosed) {
	auto ws = makeSocket();
	CHECK(ws->isClosed());
	ws->changeState(State::Connecting);
	CHECK(!ws->isClosed());
}

TEST(WebSocket, maxMessageSize) {
	rtc::WebSocket::Configuration config;
	config.maxMessageSize = 0;
	CHECK_EQ(makeSocket(config)->maxMessageSize(), size_t(0));
	config.maxMessageSize = std::numeric_limits<size_t>::max();
	CHECK_EQ(makeSocket(config)->maxMessageSize(), std::numeric_limits<size_t>::max());
}

TEST(WebSocket, receive) {
	auto ws = makeSocket();
	CHECK(!ws->receive());
	ws->incoming(text("a"));
	ws->incoming(make_message(binary{byte(1)}));
	CHECK_EQ(asString(ws->receive()), string("a"));
	auto next = ws->receive();
	CHECK(next);
	CHECK_EQ(std::get<binary>(*next), binary{byte(1)});
	CHECK(!ws->receive());
}

TEST(WebSocket, peek) {
	auto ws = makeSocket();
	CHECK(!ws->peek());
	ws->incoming(text("p"));
	CHECK_EQ(asString(ws->peek()), string("p"));
	CHECK_EQ(asString(ws->peek()), string("p"));
}

TEST(WebSocket, availableAmount) {
	auto ws = makeSocket();
	ws->incoming(text("abc"));
	ws->incoming(make_message(binary(4)));
	CHECK_EQ(ws->availableAmount(), size_t(7));
	ws->receive();
	CHECK_EQ(ws->availableAmount(), size_t(4));
}

TEST(WebSocket, changeState) {
	auto ws = makeSocket();
	CHECK(!ws->changeState(State::Closed));
	CHECK(ws->changeState(State::Connecting));
	CHECK(!ws->changeState(State::Connecting));
	CHECK(ws->changeState(State::Open));
	CHECK(ws->state == State::Open);
}

TEST(WebSocket, outgoing) {
	Server server;
	auto ws = makeSocket();
	std::atomic<int> messages = 0;
	ws->messageCallback = [&](message_variant) { ++messages; };
	ws->open(server.url(), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK(ws->outgoing(text("echo")));
	CHECK(waitFor([&]() { return messages == 1; }));
	ws->remoteClose();
}

TEST(WebSocket, outgoing_errors) {
	auto ws = makeSocket();
	CHECK_THROWS_AS(ws->outgoing(text("x")), std::runtime_error);
	ws->changeState(State::Open); // open but without transport
	CHECK_THROWS_AS(ws->outgoing(text("x")), std::runtime_error);
	ws->changeState(State::Closed);
}

TEST(WebSocket, incoming) {
	auto ws = makeSocket();
	int available = 0;
	ws->availableCallback = [&]() { ++available; };
	ws->incoming(text("1"));
	ws->incoming(text("2"));
	ws->incoming(make_message(binary{byte(0)}, Message::Control)); // ignored
	CHECK_EQ(available, 1);
	CHECK_EQ(ws->availableAmount(), size_t(2));
}

TEST(WebSocket, incoming_nullCloses) {
	auto ws = makeSocket();
	int closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->changeState(State::Open);
	ws->incoming(nullptr);
	CHECK(ws->isClosed());
	CHECK_EQ(closed, 1);
}

TEST(websocket, emplaceTransport) {
	// Covered through setTcpTransport(): a transport started on a closed socket is discarded
	auto ws = makeSocket();
	auto transport = std::make_shared<impl::TcpTransport>("127.0.0.1", "1", nullptr);
	CHECK(ws->isClosed());
	CHECK(!ws->setTcpTransport(transport));
	CHECK(!ws->getTcpTransport());
}

TEST(WebSocket, setTcpTransport) {
	auto ws = makeSocket();
	CHECK_THROWS_AS(ws->setTcpTransport(nullptr), std::logic_error);

	uint16_t port = 0;
	int fd = listenLoopback(port); // connects, but never answers the handshake
	ws->changeState(State::Connecting);
	auto transport =
	    std::make_shared<impl::TcpTransport>("127.0.0.1", std::to_string(port), nullptr);
	CHECK(ws->setTcpTransport(transport) == transport);
	CHECK(ws->getTcpTransport() == transport);
	// A second transport is refused and the socket is closed
	auto other = std::make_shared<impl::TcpTransport>("127.0.0.1", std::to_string(port), nullptr);
	CHECK_THROWS_AS(ws->setTcpTransport(other), std::runtime_error);
	CHECK(ws->isClosed());
	::close(fd);
}

TEST(WebSocket, initProxyTransport) {
	Server server;
	HttpProxy proxy;
	rtc::WebSocket::Configuration config;
	config.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", proxy.port);
	auto ws = makeSocket(config);
	std::atomic<int> messages = 0;
	ws->messageCallback = [&](message_variant) { ++messages; };
	ws->open(server.url("/via-proxy"), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK_EQ(proxy.receivedRequest().rfind(
	             "CONNECT 127.0.0.1:" + std::to_string(server.port()) + " HTTP/1.1\r\n", 0),
	         size_t(0));
	CHECK(ws->initProxyTransport()); // already set: returned as is
	ws->outgoing(text("hello"));
	CHECK(waitFor([&]() { return messages == 1; }));
	ws->remoteClose();
}

TEST(WebSocket, initProxyTransport_refused) {
	HttpProxy proxy("HTTP/1.1 403 Forbidden\r\n\r\n");
	rtc::WebSocket::Configuration config;
	config.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", proxy.port);
	auto ws = makeSocket(config);
	std::mutex mutex;
	std::vector<string> errors;
	ws->errorCallback = [&](string e) {
		std::lock_guard lock(mutex);
		errors.push_back(e);
	};
	ws->open("ws://127.0.0.1:1/", {});
	CHECK(waitFor([&]() { return ws->isClosed(); }));
	std::lock_guard lock(mutex);
	CHECK(!errors.empty());
	CHECK_EQ(errors[0], string("Proxy connection failed"));
}

TEST(WebSocket, initProxyTransport_hangUp) {
	HttpProxy proxy(""); // closes the connection without answering
	rtc::WebSocket::Configuration config;
	config.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", proxy.port);
	auto ws = makeSocket(config);
	std::atomic<int> opened = 0;
	ws->openCallback = [&]() { ++opened; };
	ws->open("ws://127.0.0.1:1/", {});
	CHECK(waitFor([&]() { return ws->isClosed(); }));
	CHECK_EQ(opened.load(), 0);
}

TEST(WebSocket, initProxyTransport_noTcpTransport) {
	auto ws = makeSocket();
	CHECK_THROWS_AS(ws->initProxyTransport(), std::runtime_error);
}

TEST(WebSocket, initTlsTransport) {
	rtc::WebSocketServer::Configuration config;
	config.enableTls = true;
	Server server(config);
	rtc::WebSocket::Configuration clientConfig;
	clientConfig.disableTlsVerification = true;
	auto ws = makeSocket(clientConfig);
	ws->open("wss://127.0.0.1:" + std::to_string(server.port()) + "/", {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK(ws->getTlsTransport());
	CHECK(ws->initTlsTransport() == ws->getTlsTransport());
	ws->remoteClose();
	CHECK(!ws->getTlsTransport());
}

TEST(WebSocket, initTlsTransport_viaProxy) {
	rtc::WebSocketServer::Configuration serverConfig;
	serverConfig.enableTls = true;
	Server server(serverConfig);
	HttpProxy proxy;
	rtc::WebSocket::Configuration config;
	config.disableTlsVerification = true;
	config.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", proxy.port);
	auto ws = makeSocket(config);
	ws->open("wss://127.0.0.1:" + std::to_string(server.port()) + "/", {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	ws->remoteClose();
}

TEST(WebSocket, initTlsTransport_ipv6ZoneStripped) {
	auto ws = makeSocket();
	std::atomic<int> closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->open("wss://[::1%25lo]:1/", {}); // nothing listening, fails at TCP level
	CHECK(waitFor([&]() { return closed == 1; }));
}

TEST(WebSocket, initTlsTransport_ipv6Literal) {
	rtc::WebSocketServer::Configuration serverConfig;
	serverConfig.port = 0;
	serverConfig.bindAddress = "::1";
	serverConfig.enableTls = true;
	shared_ptr<rtc::WebSocket> incoming;
	rtc::WebSocketServer server(serverConfig);
	server.onClient([&](shared_ptr<rtc::WebSocket> ws) { std::atomic_store(&incoming, ws); });
	rtc::WebSocket::Configuration config;
	config.disableTlsVerification = true;
	auto ws = makeSocket(config);
	// IPv6 literal over TLS (the host name passed to TLS contains ':')
	ws->open("wss://[::1]:" + std::to_string(server.port()) + "/", {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	ws->remoteClose();
	server.stop();
}

TEST(WebSocket, initTlsTransport_noTcpTransport) {
	auto ws = makeSocket();
	CHECK_THROWS_AS(ws->initTlsTransport(), std::runtime_error);
	rtc::WebSocket::Configuration config;
	config.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", 1);
	CHECK_THROWS_AS(makeSocket(config)->initTlsTransport(), std::runtime_error);
}

TEST(WebSocket, initWsTransport) {
	Server server;
	auto ws = makeSocket();
	ws->open(server.url(), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	auto transport = ws->getWsTransport();
	CHECK(transport);
	CHECK(ws->initWsTransport() == transport);
	ws->remoteClose();
}

TEST(WebSocket, initWsTransport_handshakeRejected) {
	RawServer raw("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n");
	auto ws = makeSocket();
	std::mutex mutex;
	std::vector<string> errors;
	ws->errorCallback = [&](string e) {
		std::lock_guard lock(mutex);
		errors.push_back(e);
	};
	ws->open("ws://127.0.0.1:" + std::to_string(raw.port) + "/", {});
	CHECK(waitFor([&]() { return ws->isClosed(); }));
	std::lock_guard lock(mutex);
	CHECK(!errors.empty());
	CHECK_EQ(errors[0], string("WebSocket connection failed"));
}

TEST(WebSocket, initWsTransport_garbageResponse) {
	string garbage(1, '\0');
	garbage += "\xff garbage without line breaks";
	RawServer raw(garbage);
	rtc::WebSocket::Configuration config;
	config.connectionTimeout = 300ms;
	auto ws = makeSocket(config);
	ws->open("ws://127.0.0.1:" + std::to_string(raw.port) + "/", {});
	CHECK(waitFor([&]() { return ws->isClosed(); }));
}

TEST(WebSocket, initWsTransport_noLowerTransport) {
	CHECK_THROWS_AS(makeSocket()->initWsTransport(), std::runtime_error);
	rtc::WebSocket::Configuration proxied;
	proxied.proxyServer = ProxyServer(ProxyServer::Type::Http, "127.0.0.1", 1);
	CHECK_THROWS_AS(makeSocket(proxied)->initWsTransport(), std::runtime_error);
	auto certificate = std::make_shared<impl::Certificate>(
	    impl::Certificate::Generate(CertificateType::Default, "localhost"));
	auto secure = std::make_shared<ImplWebSocket>(nullopt, certificate);
	CHECK_THROWS_AS(secure->initWsTransport(), std::runtime_error);
}

TEST(WebSocket, getTcpTransport) {
	Server server;
	auto ws = makeSocket();
	CHECK(!ws->getTcpTransport());
	ws->open(server.url(), {});
	CHECK(ws->getTcpTransport());
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK_EQ(ws->getTcpTransport()->remoteAddress(), "127.0.0.1:" + std::to_string(server.port()));
	ws->remoteClose();
}

TEST(WebSocket, getTlsTransport) {
	Server server;
	auto ws = makeSocket();
	ws->open(server.url(), {});
	CHECK(waitFor([&]() { return ws->isOpen(); }));
	CHECK(!ws->getTlsTransport()); // plain ws
	ws->remoteClose();
}

TEST(WebSocket, getWsTransport) {
	auto ws = makeSocket();
	CHECK(!ws->getWsTransport());
}

TEST(WebSocket, getWsHandshake) {
	auto ws = makeSocket();
	CHECK(!ws->getWsHandshake());
	ws->open("ws://127.0.0.1:1/path?q=1#frag", {});
	auto handshake = ws->getWsHandshake();
	CHECK(handshake);
	CHECK_EQ(handshake->path(), string("/path?q=1"));
	CHECK_EQ(handshake->host(), string("127.0.0.1:1"));
	ws->remoteClose();
}

TEST(WebSocket, closeTransports) {
	auto ws = makeSocket();
	int closed = 0;
	ws->closedCallback = [&]() { ++closed; };
	ws->closeTransports(); // already closed
	CHECK_EQ(closed, 0);
	ws->changeState(State::Open);
	ws->closeTransports();
	CHECK(ws->isClosed());
	CHECK_EQ(closed, 1);
}

TEST(WebSocket, scheduleConnectionTimeout) {
	uint16_t port = 0;
	int fd = listenLoopback(port); // accepts but never answers the handshake
	rtc::WebSocket::Configuration config;
	config.connectionTimeout = 50ms;
	auto ws = makeSocket(config);
	std::mutex mutex;
	string error;
	ws->errorCallback = [&](string e) {
		std::lock_guard lock(mutex);
		error = e;
	};
	ws->open("ws://127.0.0.1:" + std::to_string(port) + "/", {});
	CHECK(waitFor([&]() { return ws->isClosed(); }));
	::close(fd);
	std::lock_guard lock(mutex);
	CHECK_EQ(error, string("Connection timed out"));
}

TEST(WebSocket, scheduleConnectionTimeout_disabled) {
	uint16_t port = 0;
	int fd = listenLoopback(port);
	rtc::WebSocket::Configuration config;
	config.connectionTimeout = 0ms;
	config.tcpConnectionTimeout = 0ms;
	config.pingInterval = 0ms;
	auto ws = makeSocket(config);
	ws->open("ws://127.0.0.1:" + std::to_string(port) + "/", {});
	std::this_thread::sleep_for(100ms);
	CHECK(ws->state == State::Connecting); // no timeout
	ws->remoteClose();
	::close(fd);
}

#endif
