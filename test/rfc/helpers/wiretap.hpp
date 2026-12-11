/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// WireTap: a UDP relay between peer 1 and peer 2 on 127.0.0.1
//
// Peer 1's candidates are rewritten to point at socket s1 and peer 2's at socket s2:
// peer 1 sends to s2 and the tap forwards from s1 to peer 2, and the other way around.
// Each peer must be bound to 127.0.0.1 so it has a single host candidate.

#pragma once

#include "peers.hpp"
#include "wire.hpp"

#if STORY_HAVE_SOCKETS
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace story {

class WireTap {
public:
	struct Datagram {
		int from;      // 1 or 2
		vector<uint8_t> data;
		int dscp;      // -1 if unknown
		Kind kind;
	};

	enum class Action { Forward, Drop };

	// Called for each datagram before it is forwarded, it may modify the data
	std::function<Action(int from, vector<uint8_t> &data)> filter;
	// Number of extra copies to send for a datagram (replay)
	std::function<int(int from, const vector<uint8_t> &data)> duplicate;

	WireTap() {
		mSocket[0] = openSocket();
		mSocket[1] = openSocket();
		mThread = std::thread([this] { loop(); });
	}

	~WireTap() {
		mStop = true;
		if (mThread.joinable())
			mThread.join();
		::close(mSocket[0]);
		::close(mSocket[1]);
	}

	WireTap(const WireTap &) = delete;

	// Configures the peer connections to only use 127.0.0.1 and routes them through the tap
	void attach(Peers &peers) {
		peers.config1.bindAddress = "127.0.0.1";
		peers.config2.bindAddress = "127.0.0.1";
		peers.mapCandidate = [this](int from, rtc::Candidate c) { return rewrite(from, c); };
	}

	std::optional<rtc::Candidate> rewrite(int from, rtc::Candidate c) {
		if (!c.isResolved())
			c.resolve(rtc::Candidate::ResolveMode::Simple);
		if (c.type() != rtc::Candidate::Type::Host ||
		    c.transportType() != rtc::Candidate::TransportType::Udp || c.address() != "127.0.0.1")
			return std::nullopt;
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(*c.port());
		{
			std::lock_guard lock(mMutex);
			mPeer[from - 1] = addr;
			mHasPeer[from - 1] = true;
		}
		c.changeAddress("127.0.0.1", localPort(from == 1 ? 0 : 1));
		return c;
	}

	vector<Datagram> datagrams() {
		std::lock_guard lock(mMutex);
		return mLog;
	}

	vector<Datagram> datagrams(Kind kind) {
		vector<Datagram> out;
		for (auto &d : datagrams())
			if (d.kind == kind)
				out.push_back(d);
		return out;
	}

	// The last ClientHello (msgType 1) or ServerHello (msgType 2) seen on the wire
	std::optional<Hello> hello(uint8_t msgType) {
		std::optional<Hello> found;
		for (const auto &d : datagrams(Kind::Dtls))
			if (auto h = findHello(d.data, msgType))
				found = h;
		return found;
	}

	void clear() {
		std::lock_guard lock(mMutex);
		mLog.clear();
	}

private:
	static int openSocket() {
		int s = ::socket(AF_INET, SOCK_DGRAM, 0);
		if (s < 0)
			throw std::runtime_error("WireTap: socket failed");
		int one = 1;
		::setsockopt(s, IPPROTO_IP, IP_RECVTOS, &one, sizeof(one));
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0)
			throw std::runtime_error("WireTap: bind failed");
		return s;
	}

	uint16_t localPort(int index) const {
		sockaddr_in addr{};
		socklen_t len = sizeof(addr);
		::getsockname(mSocket[index], reinterpret_cast<sockaddr *>(&addr), &len);
		return ntohs(addr.sin_port);
	}

	void loop() {
		vector<uint8_t> buffer(65536);
		while (!mStop) {
			pollfd fds[2] = {{mSocket[0], POLLIN, 0}, {mSocket[1], POLLIN, 0}};
			if (::poll(fds, 2, 50) <= 0)
				continue;
			for (int i = 0; i < 2; ++i) {
				if (!(fds[i].revents & POLLIN))
					continue;
				// Socket 1 (index 0) faces peer 2, socket 2 (index 1) faces peer 1
				int from = (i == 0) ? 2 : 1;
				char control[256];
				iovec iov{buffer.data(), buffer.size()};
				sockaddr_in src{};
				msghdr msg{};
				msg.msg_name = &src;
				msg.msg_namelen = sizeof(src);
				msg.msg_iov = &iov;
				msg.msg_iovlen = 1;
				msg.msg_control = control;
				msg.msg_controllen = sizeof(control);
				ssize_t len = ::recvmsg(mSocket[i], &msg, 0);
				if (len < 0)
					continue;
				int dscp = -1;
				for (cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c))
					if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS)
						dscp = (*reinterpret_cast<uint8_t *>(CMSG_DATA(c))) >> 2;

				vector<uint8_t> data(buffer.begin(), buffer.begin() + len);
				Kind kind = classify(data);
				sockaddr_in dst{};
				bool known;
				{
					std::lock_guard lock(mMutex);
					mLog.push_back({from, data, dscp, kind});
					known = mHasPeer[from == 1 ? 1 : 0];
					dst = mPeer[from == 1 ? 1 : 0];
				}
				if (!known)
					continue;
				Action action = filter ? filter(from, data) : Action::Forward;
				if (action == Action::Drop)
					continue;
				int copies = 1 + (duplicate ? duplicate(from, data) : 0);
				// Forward from the socket that faces the destination peer
				int out = (from == 1) ? 0 : 1;
				for (int k = 0; k < copies; ++k)
					::sendto(mSocket[out], data.data(), data.size(), 0,
					         reinterpret_cast<sockaddr *>(&dst), sizeof(dst));
			}
		}
	}

	int mSocket[2];
	sockaddr_in mPeer[2] = {};
	bool mHasPeer[2] = {false, false};
	std::mutex mMutex;
	vector<Datagram> mLog;
	std::atomic<bool> mStop = false;
	std::thread mThread;
};

} // namespace story

#endif
