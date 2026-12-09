/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/pollinterrupter.hpp"

#if RTC_ENABLE_WEBSOCKET && !defined(_WIN32)

#include <chrono>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono;

namespace {

int pollOnce(PollInterrupter &interrupter, struct pollfd &pfd, int timeout) {
	interrupter.prepare(pfd);
	pfd.revents = 0;
	return ::poll(&pfd, 1, timeout);
}

bool isOpen(int fd) { return ::fcntl(fd, F_GETFD) != -1; }

} // namespace

TEST(PollInterrupter, constructor) {
	PollInterrupter interrupter;
	struct pollfd pfd = {};
	interrupter.prepare(pfd);
	CHECK_GE(pfd.fd, 0);
	CHECK_EQ(pfd.events, short(POLLIN));
	CHECK(isOpen(pfd.fd));
	// Not readable until interrupted
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 0);
	// The pipe is non-blocking
	CHECK(::fcntl(pfd.fd, F_GETFL) & O_NONBLOCK);
}

TEST(PollInterrupter, destructor) {
	int fd = -1;
	{
		PollInterrupter interrupter;
		struct pollfd pfd = {};
		interrupter.prepare(pfd);
		fd = pfd.fd;
		CHECK(isOpen(fd));
	}
	CHECK(!isOpen(fd)); // both ends are closed
}

TEST(PollInterrupter, prepare) {
	PollInterrupter interrupter;
	struct pollfd pfd = {};
	pfd.fd = -1;
	pfd.events = POLLOUT;
	interrupter.prepare(pfd);
	CHECK_GE(pfd.fd, 0);
	CHECK_EQ(pfd.events, short(POLLIN));
}

TEST(PollInterrupter, process) {
	PollInterrupter interrupter;
	struct pollfd pfd = {};
	for (int i = 0; i < 10; ++i)
		interrupter.interrupt();
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 1);
	interrupter.process(pfd); // drains every pending byte
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 0);

	// No POLLIN: nothing to do
	pfd.revents = 0;
	interrupter.process(pfd);
}

TEST(PollInterrupter, interrupt) {
	PollInterrupter interrupter;
	struct pollfd pfd = {};
	interrupter.interrupt();
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 1);
	CHECK(pfd.revents & POLLIN);
}

TEST(PollInterrupter, interrupt_wakesBlockingPoll) {
	PollInterrupter interrupter;
	const auto start = steady_clock::now();
	std::thread t([&]() {
		std::this_thread::sleep_for(milliseconds(20));
		interrupter.interrupt();
	});
	struct pollfd pfd = {};
	int ret = pollOnce(interrupter, pfd, 5000);
	t.join();
	CHECK_EQ(ret, 1);
	CHECK_LT(steady_clock::now() - start, steady_clock::duration(seconds(2)));
	interrupter.process(pfd);
}

TEST(PollInterrupter, interrupt_pipeFull) {
	// Interrupting more often than the pipe can hold must not block or fail
	PollInterrupter interrupter;
	for (int i = 0; i < 200000; ++i)
		interrupter.interrupt();
	struct pollfd pfd = {};
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 1);
	interrupter.process(pfd);
	CHECK_EQ(pollOnce(interrupter, pfd, 0), 0);
}

#endif
