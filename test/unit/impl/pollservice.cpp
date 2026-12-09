/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/init.hpp"
#include "impl/pollservice.hpp"

#if RTC_ENABLE_WEBSOCKET && !defined(_WIN32)

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

using Event = PollService::Event;
using Direction = PollService::Direction;

namespace {

// Records the events delivered to a poll callback; the state is shared with the callback since
// a callback may still be in flight on the poll thread after remove() returned
class Recorder {
public:
	std::function<void(Event)> callback(int sock, bool removeOnEvent = true) {
		return [state = mState, sock, removeOnEvent](Event event) {
			if (removeOnEvent && event != Event::Error && event != Event::Timeout)
				PollService::Instance().remove(sock); // level-triggered: stop after first event
			std::lock_guard lock(state->mutex);
			state->events.push_back(event);
			state->condition.notify_all();
		};
	}

	bool waitFor(size_t count, std::chrono::milliseconds timeout = 2s) {
		std::unique_lock lock(mState->mutex);
		return mState->condition.wait_for(lock, timeout,
		                                  [&]() { return mState->events.size() >= count; });
	}

	bool waitForEvent(Event event, std::chrono::milliseconds timeout = 2s) {
		std::unique_lock lock(mState->mutex);
		return mState->condition.wait_for(lock, timeout, [&]() {
			return std::find(mState->events.begin(), mState->events.end(), event) !=
			       mState->events.end();
		});
	}

	std::vector<Event> events() {
		std::lock_guard lock(mState->mutex);
		return mState->events;
	}

private:
	struct State {
		std::mutex mutex;
		std::condition_variable condition;
		std::vector<Event> events;
	};
	shared_ptr<State> mState = std::make_shared<State>();
};

struct SocketPair {
	SocketPair() {
		if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
			throw std::runtime_error("socketpair failed");
	}
	~SocketPair() {
		closeFirst();
		closeSecond();
	}
	void closeFirst() {
		if (fds[0] >= 0)
			::close(std::exchange(fds[0], -1));
	}
	void closeSecond() {
		if (fds[1] >= 0)
			::close(std::exchange(fds[1], -1));
	}
	int fds[2] = {-1, -1};
};

} // namespace

TEST(PollService, Instance) { CHECK(&PollService::Instance() == &PollService::Instance()); }

TEST(PollService, constructor) {
	// The constructor is private: the singleton is created stopped and started by Init
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0],
	                            {Direction::Out, nullopt, recorder.callback(pair.fds[0])});
	CHECK(recorder.waitFor(1));
}

TEST(PollService, destructor) {
	// The singleton is intentionally leaked; it must survive init/cleanup cycles
	for (int i = 0; i < 3; ++i) {
		CHECK(Init::Instance().cleanup().wait_for(5s) == std::future_status::ready);
		auto token = Init::Instance().token();
		SocketPair pair;
		Recorder recorder;
		PollService::Instance().add(pair.fds[0],
		                            {Direction::Out, nullopt, recorder.callback(pair.fds[0])});
		CHECK(recorder.waitFor(1));
	}
}

TEST(PollService, start) {
	CHECK(Init::Instance().cleanup().wait_for(5s) == std::future_status::ready);
	auto token = Init::Instance().token(); // starts the poll thread
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0],
	                            {Direction::In, nullopt, recorder.callback(pair.fds[0])});
	CHECK_EQ(::write(pair.fds[1], "x", 1), ssize_t(1));
	CHECK(recorder.waitFor(1));
	CHECK_EQ(recorder.events(), (std::vector<Event>{Event::In}));
}

TEST(PollService, join) {
	{
		auto token = Init::Instance().token();
		CHECK(token != nullptr);
	}
	// Cleanup joins the poll thread; joining again is a no-op
	CHECK(Init::Instance().cleanup().wait_for(5s) == std::future_status::ready);
	PollService::Instance().join();
}

TEST(PollService, add) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0],
	                            {Direction::Both, nullopt, recorder.callback(pair.fds[0], false)});
	CHECK(recorder.waitFor(1)); // writable immediately
	PollService::Instance().remove(pair.fds[0]);
	auto events = recorder.events();
	CHECK_EQ(events.front(), Event::Out);
}

TEST(PollService, add_timeout) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	const auto start = std::chrono::steady_clock::now();
	PollService::Instance().add(pair.fds[0], {Direction::In, 20ms, recorder.callback(pair.fds[0])});
	CHECK(recorder.waitFor(1));
	CHECK_GE(std::chrono::steady_clock::now() - start, std::chrono::steady_clock::duration(20ms));
	CHECK_EQ(recorder.events(), (std::vector<Event>{Event::Timeout}));
	// The socket is unregistered after a timeout
	std::this_thread::sleep_for(40ms);
	CHECK_EQ(recorder.events().size(), size_t(1));
}

TEST(PollService, add_timeoutRearmedByActivity) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0],
	                            {Direction::In, 50ms, recorder.callback(pair.fds[0], false)});
	CHECK_EQ(::write(pair.fds[1], "x", 1), ssize_t(1));
	CHECK(recorder.waitFor(1));
	char c;
	CHECK_EQ(::read(pair.fds[0], &c, 1), ssize_t(1));
	const auto readTime = std::chrono::steady_clock::now();
	CHECK(recorder.waitForEvent(Event::Timeout)); // then the timeout fires, rearmed from activity
	CHECK_GE(std::chrono::steady_clock::now() - readTime,
	         std::chrono::steady_clock::duration(40ms));
	auto events = recorder.events();
	CHECK_EQ(events.front(), Event::In);
	CHECK_EQ(events.back(), Event::Timeout);
}

TEST(PollService, add_hangup) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0],
	                            {Direction::In, nullopt, recorder.callback(pair.fds[0])});
	pair.closeSecond(); // peer closed: POLLIN/POLLHUP reported as In
	CHECK(recorder.waitFor(1));
	auto events = recorder.events();
	CHECK_EQ(events.front(), Event::In);
}

TEST(PollService, add_error) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	// Peer closed and only interested in output: POLLHUP without POLLIN events is an error
	pair.closeSecond();
	int sock = pair.fds[0];
	PollService::Instance().add(sock, {Direction::Out, nullopt, recorder.callback(sock, false)});
	CHECK(recorder.waitFor(1));
	auto events = recorder.events();
	CHECK(events.front() == Event::Error || events.front() == Event::Out);
	PollService::Instance().remove(sock);
}

TEST(PollService, add_invalidDescriptor) {
	auto token = Init::Instance().token();
	int fds[2];
	CHECK_EQ(::pipe(fds), 0);
	::close(fds[0]);
	::close(fds[1]);
	Recorder recorder;
	// A closed descriptor yields POLLNVAL: reported as an error and unregistered
	PollService::Instance().add(fds[0], {Direction::In, nullopt, recorder.callback(fds[0], false)});
	CHECK(recorder.waitFor(1));
	CHECK_EQ(recorder.events(), (std::vector<Event>{Event::Error}));
}

TEST(PollService, add_replace) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder first, second;
	PollService::Instance().add(pair.fds[0], {Direction::In, 1h, first.callback(pair.fds[0])});
	PollService::Instance().add(pair.fds[0],
	                            {Direction::In, nullopt, second.callback(pair.fds[0])});
	CHECK_EQ(::write(pair.fds[1], "x", 1), ssize_t(1));
	CHECK(second.waitFor(1));
	CHECK(first.events().empty());
}

TEST(PollService, remove) {
	auto token = Init::Instance().token();
	SocketPair pair;
	Recorder recorder;
	PollService::Instance().add(pair.fds[0], {Direction::In, 20ms, recorder.callback(pair.fds[0])});
	PollService::Instance().remove(pair.fds[0]);
	PollService::Instance().remove(pair.fds[0]); // removing twice is harmless
	CHECK_EQ(::write(pair.fds[1], "x", 1), ssize_t(1));
	CHECK(!recorder.waitFor(1, 60ms)); // neither data nor timeout reported
}

TEST(PollService, runLoop) {
	// Many sockets with different directions and timeouts are served by the same loop
	auto token = Init::Instance().token();
	const int count = 16;
	std::vector<std::unique_ptr<SocketPair>> pairs;
	std::vector<std::unique_ptr<Recorder>> recorders;
	for (int i = 0; i < count; ++i) {
		pairs.push_back(std::make_unique<SocketPair>());
		recorders.push_back(std::make_unique<Recorder>());
		int sock = pairs.back()->fds[0];
		auto direction = i % 3 == 0 ? Direction::In : Direction::Out;
		optional<PollService::clock::duration> timeout;
		if (i % 3 == 0)
			timeout = std::chrono::milliseconds(5 + i);
		PollService::Instance().add(sock, {direction, timeout, recorders.back()->callback(sock)});
	}
	for (int i = 0; i < count; ++i) {
		CHECK(recorders[i]->waitFor(1));
		auto events = recorders[i]->events();
		CHECK_EQ(events.front(), i % 3 == 0 ? Event::Timeout : Event::Out);
	}
}

TEST(pollservice, operator_shl) {
	auto str = [](Direction direction) {
		std::ostringstream out;
		out << direction;
		return out.str();
	};
	CHECK_EQ(str(Direction::In), string("in"));
	CHECK_EQ(str(Direction::Out), string("out"));
	CHECK_EQ(str(Direction::Both), string("both"));
	CHECK_EQ(str(static_cast<Direction>(42)), string("unknown"));
}

#endif
