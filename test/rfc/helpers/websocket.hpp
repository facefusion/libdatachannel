/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Raw TCP sockets and WebSocket frames (RFC 6455) for byte-level WebSocket stories

#pragma once

#include "encoding.hpp"
#include "story.hpp"

#if STORY_HAVE_SOCKETS
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if STORY_HAVE_SOCKETS

namespace story {

class TcpClient {
public:
	explicit TcpClient(uint16_t port) {
		mSocket = ::socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(port);
		if (::connect(mSocket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
			throw std::runtime_error("TcpClient: connect failed");
	}

	explicit TcpClient(int socket) : mSocket(socket) {}

	~TcpClient() { ::close(mSocket); }

	TcpClient(const TcpClient &) = delete;

	void send(const string &data) { send(vector<uint8_t>(data.begin(), data.end())); }

	void send(const vector<uint8_t> &data) {
		size_t sent = 0;
		while (sent < data.size()) {
			ssize_t n = ::send(mSocket, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
			if (n <= 0)
				return;
			sent += size_t(n);
		}
	}

	// Reads until the predicate holds, the peer closes or the timeout expires
	// Returns false if the connection was closed by the peer
	bool readUntil(std::function<bool(const vector<uint8_t> &)> done,
	               std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!done(mBuffer)) {
			auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
			    deadline - std::chrono::steady_clock::now());
			if (left.count() <= 0)
				return true;
			pollfd fd{mSocket, POLLIN, 0};
			if (::poll(&fd, 1, int(left.count())) <= 0)
				continue;
			uint8_t chunk[4096];
			ssize_t n = ::recv(mSocket, chunk, sizeof(chunk), 0);
			if (n <= 0) {
				mClosed = true;
				return false;
			}
			mBuffer.insert(mBuffer.end(), chunk, chunk + n);
		}
		return true;
	}

	// Reads the HTTP response head (up to the empty line) and removes it from the buffer
	std::optional<string> readHttpHead(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		static const string end = "\r\n\r\n";
		readUntil(
		    [](const vector<uint8_t> &b) {
			    return std::search(b.begin(), b.end(), end.begin(), end.end()) != b.end();
		    },
		    timeout);
		auto it = std::search(mBuffer.begin(), mBuffer.end(), end.begin(), end.end());
		if (it == mBuffer.end())
			return std::nullopt;
		string head(mBuffer.begin(), it + 4);
		mBuffer.erase(mBuffer.begin(), it + 4);
		return head;
	}

	// True if the peer closed the TCP connection within the timeout
	bool waitClosed(std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
		readUntil([](const vector<uint8_t> &) { return false; }, timeout);
		return mClosed;
	}

	vector<uint8_t> &buffer() { return mBuffer; }
	bool closed() const { return mClosed; }

private:
	int mSocket = -1;
	vector<uint8_t> mBuffer;
	bool mClosed = false;
};

class TcpServer {
public:
	TcpServer() {
		mSocket = ::socket(AF_INET, SOCK_STREAM, 0);
		int one = 1;
		::setsockopt(mSocket, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = 0;
		if (::bind(mSocket, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0 ||
		    ::listen(mSocket, 4) < 0)
			throw std::runtime_error("TcpServer: bind/listen failed");
	}

	~TcpServer() { ::close(mSocket); }

	uint16_t port() const {
		sockaddr_in addr{};
		socklen_t len = sizeof(addr);
		::getsockname(mSocket, reinterpret_cast<sockaddr *>(&addr), &len);
		return ntohs(addr.sin_port);
	}

	std::unique_ptr<TcpClient> accept(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
		pollfd fd{mSocket, POLLIN, 0};
		if (::poll(&fd, 1, int(timeout.count())) <= 0)
			return nullptr;
		int s = ::accept(mSocket, nullptr, nullptr);
		if (s < 0)
			return nullptr;
		return std::make_unique<TcpClient>(s);
	}

private:
	int mSocket = -1;
};

// WebSocket frame (RFC 6455 section 5.2)
struct WsFrame {
	bool fin = true;
	uint8_t rsv = 0; // RSV1-3 in the low 3 bits
	uint8_t opcode = 1;
	bool masked = false;
	vector<uint8_t> payload;
};

inline vector<uint8_t> encodeWsFrame(const WsFrame &f, uint32_t maskKey = 0x37fa213d) {
	vector<uint8_t> out;
	out.push_back(uint8_t((f.fin ? 0x80 : 0) | ((f.rsv & 0x7) << 4) | (f.opcode & 0x0F)));
	uint8_t maskBit = f.masked ? 0x80 : 0;
	size_t len = f.payload.size();
	if (len < 126) {
		out.push_back(uint8_t(maskBit | len));
	} else if (len < 65536) {
		out.push_back(uint8_t(maskBit | 126));
		out.push_back(uint8_t(len >> 8));
		out.push_back(uint8_t(len));
	} else {
		out.push_back(uint8_t(maskBit | 127));
		for (int i = 7; i >= 0; --i)
			out.push_back(uint8_t(uint64_t(len) >> (8 * i)));
	}
	uint8_t key[4] = {uint8_t(maskKey >> 24), uint8_t(maskKey >> 16), uint8_t(maskKey >> 8),
	                  uint8_t(maskKey)};
	if (f.masked)
		out.insert(out.end(), key, key + 4);
	for (size_t i = 0; i < len; ++i)
		out.push_back(f.masked ? uint8_t(f.payload[i] ^ key[i % 4]) : f.payload[i]);
	return out;
}

// Decodes one frame from the front of the buffer, removing it
inline std::optional<WsFrame> decodeWsFrame(vector<uint8_t> &b) {
	if (b.size() < 2)
		return std::nullopt;
	WsFrame f;
	f.fin = (b[0] & 0x80) != 0;
	f.rsv = (b[0] >> 4) & 0x7;
	f.opcode = b[0] & 0x0F;
	f.masked = (b[1] & 0x80) != 0;
	size_t len = b[1] & 0x7F;
	size_t pos = 2;
	if (len == 126) {
		if (b.size() < 4)
			return std::nullopt;
		len = be16(&b[2]);
		pos = 4;
	} else if (len == 127) {
		if (b.size() < 10)
			return std::nullopt;
		len = 0;
		for (int i = 0; i < 8; ++i)
			len = (len << 8) | b[2 + i];
		pos = 10;
	}
	uint8_t key[4] = {0, 0, 0, 0};
	if (f.masked) {
		if (b.size() < pos + 4)
			return std::nullopt;
		std::memcpy(key, &b[pos], 4);
		pos += 4;
	}
	if (b.size() < pos + len)
		return std::nullopt;
	f.payload.assign(b.begin() + pos, b.begin() + pos + len);
	if (f.masked)
		for (size_t i = 0; i < len; ++i)
			f.payload[i] ^= key[i % 4];
	b.erase(b.begin(), b.begin() + pos + len);
	return f;
}

inline bool hasCompleteWsFrame(const vector<uint8_t> &b) {
	vector<uint8_t> copy = b;
	return decodeWsFrame(copy).has_value();
}

inline string WsAccept(const string &key) {
	return base64(sha1(key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

} // namespace story

#endif
