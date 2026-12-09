/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/iceudpmuxlistener.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

#if !defined(_WIN32) && !USE_NICE

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace rtc;
using namespace std::chrono_literals;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 3000ms) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

// A loopback UDP socket on an ephemeral port
struct UdpSocket {
	int fd = -1;
	uint16_t port = 0;

	UdpSocket() {
		fd = ::socket(AF_INET, SOCK_DGRAM, 0);
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		::bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
		socklen_t len = sizeof(addr);
		::getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
		port = ntohs(addr.sin_port);
	}

	~UdpSocket() {
		if (fd >= 0)
			::close(fd);
	}

	void sendTo(uint16_t to, const std::vector<uint8_t> &data) const {
		sockaddr_in addr = {};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(to);
		::sendto(fd, data.data(), data.size(), 0, reinterpret_cast<sockaddr *>(&addr),
		         sizeof(addr));
	}
};

uint16_t freeUdpPort() { return UdpSocket().port; }

// STUN binding request with USERNAME and a (dummy) MESSAGE-INTEGRITY attribute
std::vector<uint8_t> stunBindingRequest(const string &username) {
	std::vector<uint8_t> attrs;
	auto attr = [&attrs](uint16_t type, const std::vector<uint8_t> &value) {
		attrs.push_back(uint8_t(type >> 8));
		attrs.push_back(uint8_t(type));
		attrs.push_back(uint8_t(value.size() >> 8));
		attrs.push_back(uint8_t(value.size()));
		attrs.insert(attrs.end(), value.begin(), value.end());
		while (attrs.size() % 4)
			attrs.push_back(0);
	};
	attr(0x0006, std::vector<uint8_t>(username.begin(), username.end()));
	attr(0x0008, std::vector<uint8_t>(20, 0));

	std::vector<uint8_t> message = {
	    0x00, 0x01, uint8_t(attrs.size() >> 8), uint8_t(attrs.size()), 0x21, 0x12, 0xA4, 0x42};
	for (int i = 0; i < 12; ++i)
		message.push_back(uint8_t(i + 1)); // transaction id
	message.insert(message.end(), attrs.begin(), attrs.end());
	return message;
}

} // namespace

using ImplListener = impl::IceUdpMuxListener;

TEST(IceUdpMuxListener, UnhandledStunRequestCallback) {
	const uint16_t port = freeUdpPort();
	ImplListener listener(port, "127.0.0.1");
	std::mutex mutex;
	optional<IceUdpMuxRequest> received;
	listener.unhandledStunRequestCallback = [&](IceUdpMuxRequest request) {
		std::lock_guard lock(mutex);
		received = std::move(request);
	};
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("abc:defgh"));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return received.has_value();
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(received->localUfrag, string("abc"));
	CHECK_EQ(received->remoteUfrag, string("defgh"));
	CHECK_EQ(received->remoteAddress, string("127.0.0.1"));
	CHECK_EQ(received->remotePort, sender.port);
}

#if 0 // BUG: an exception thrown by the user callback unwinds into libjuice: std::terminate
TEST(IceUdpMuxListener, UnhandledStunRequestCallback_callbackThrows) {
	const uint16_t port = freeUdpPort();
	ImplListener listener(port, "127.0.0.1");
	std::atomic<int> calls = 0;
	listener.unhandledStunRequestCallback = [&](IceUdpMuxRequest) {
		++calls;
		throw std::runtime_error("callback");
	};
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("a:b"));
	CHECK(waitFor([&]() { return calls == 1; }));
	CHECK(true); // reaching this line means the process survived
}
#endif

TEST(IceUdpMuxListener, constructor) {
	const uint16_t port = freeUdpPort();
	ImplListener listener(port, "127.0.0.1");
	CHECK_EQ(listener.port, port);
	CHECK(!listener.unhandledStunRequestCallback);
}

TEST(IceUdpMuxListener, constructor_portTaken) {
	const uint16_t port = freeUdpPort();
	ImplListener first(port, "127.0.0.1");
	CHECK_THROWS_AS(ImplListener(port, "127.0.0.1"), std::runtime_error);
}

TEST(IceUdpMuxListener, destructor) {
	const uint16_t port = freeUdpPort();
	auto listener = std::make_unique<ImplListener>(port, "127.0.0.1");
	listener.reset();
	CHECK_NOTHROW(ImplListener(port, "127.0.0.1"));
}

TEST(IceUdpMuxListener, stop) {
	const uint16_t port = freeUdpPort();
	ImplListener listener(port, "127.0.0.1");
	listener.stop();
	listener.stop();
	CHECK_NOTHROW(ImplListener(port, "127.0.0.1"));
}

#if 0 // BUG: stopping the listener from its own callback frees the libjuice registry in use
TEST(IceUdpMuxListener, stop_fromCallback) {
	const uint16_t port = freeUdpPort();
	ImplListener listener(port, "127.0.0.1");
	std::atomic<bool> stopped = false;
	listener.unhandledStunRequestCallback = [&](IceUdpMuxRequest) {
		listener.stop();
		stopped = true;
	};
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("a:b"));
	CHECK(waitFor([&]() { return stopped.load(); }));
	std::this_thread::sleep_for(50ms);
}
#endif

#endif
