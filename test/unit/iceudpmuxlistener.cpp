/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/iceudpmuxlistener.hpp"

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

TEST(IceUdpMuxListener, constructor) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	CHECK_EQ(listener.port(), port);
}

TEST(IceUdpMuxListener, constructor_anyAddress) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port);
	CHECK_EQ(listener.port(), port);
}

TEST(IceUdpMuxListener, constructor_portTaken) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener first(port, "127.0.0.1");
	// Only one listener may be registered per port
	CHECK_THROWS_AS(IceUdpMuxListener(port, "127.0.0.1"), std::runtime_error);
}

TEST(IceUdpMuxListener, constructor_invalidAddress) {
	CHECK_THROWS_AS(IceUdpMuxListener(freeUdpPort(), "not-an-address"), std::runtime_error);
}

TEST(IceUdpMuxListener, destructor) {
	const uint16_t port = freeUdpPort();
	{
		IceUdpMuxListener listener(port, "127.0.0.1");
	}
	// The port is released and can be listened on again
	CHECK_NOTHROW(IceUdpMuxListener(port, "127.0.0.1"));
}

TEST(IceUdpMuxListener, stop) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	std::atomic<int> requests = 0;
	listener.OnUnhandledStunRequest([&](IceUdpMuxRequest) { ++requests; });
	listener.stop();
	listener.stop(); // idempotent
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("local:remote"));
	std::this_thread::sleep_for(50ms);
	CHECK_EQ(requests.load(), 0);
	CHECK_NOTHROW(IceUdpMuxListener(port, "127.0.0.1"));
}

TEST(IceUdpMuxListener, port) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	listener.stop();
	CHECK_EQ(listener.port(), port); // unchanged after stop
}

TEST(IceUdpMuxListener, OnUnhandledStunRequest) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	std::mutex mutex;
	std::vector<IceUdpMuxRequest> requests;
	listener.OnUnhandledStunRequest([&](IceUdpMuxRequest request) {
		std::lock_guard lock(mutex);
		requests.push_back(std::move(request));
	});
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("localUfrag:remoteUfrag"));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return !requests.empty();
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(requests[0].localUfrag, string("localUfrag"));
	CHECK_EQ(requests[0].remoteUfrag, string("remoteUfrag"));
	CHECK_EQ(requests[0].remoteAddress, string("127.0.0.1"));
	CHECK_EQ(requests[0].remotePort, sender.port);
}

TEST(IceUdpMuxListener, OnUnhandledStunRequest_malformedIgnored) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	std::atomic<int> requests = 0;
	listener.OnUnhandledStunRequest([&](IceUdpMuxRequest) { ++requests; });
	UdpSocket sender;
	sender.sendTo(port, {0x01, 0x02, 0x03});                 // not STUN
	sender.sendTo(port, stunBindingRequest("no-separator")); // invalid username
	auto truncated = stunBindingRequest("a:b");
	truncated.resize(truncated.size() - 8);
	sender.sendTo(port, truncated);
	auto oversized = stunBindingRequest(string(600, 'u') + ":" + string(600, 'r'));
	sender.sendTo(port, oversized);
	sender.sendTo(port, stunBindingRequest(":")); // empty ufrags
	CHECK(waitFor([&]() { return requests >= 1; }));
	std::this_thread::sleep_for(50ms);
	CHECK_EQ(requests.load(), 1); // only the last, well-formed one
}

TEST(IceUdpMuxListener, OnUnhandledStunRequest_noCallback) {
	const uint16_t port = freeUdpPort();
	IceUdpMuxListener listener(port, "127.0.0.1");
	UdpSocket sender;
	sender.sendTo(port, stunBindingRequest("a:b")); // dropped without callback
	std::this_thread::sleep_for(20ms);
	std::atomic<int> requests = 0;
	listener.OnUnhandledStunRequest([&](IceUdpMuxRequest) { ++requests; });
	sender.sendTo(port, stunBindingRequest("a:b"));
	CHECK(waitFor([&]() { return requests == 1; }));
}

#endif
