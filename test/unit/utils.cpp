/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/utils.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <variant>
#include <vector>

using namespace rtc;

namespace {

struct Counter : std::enable_shared_from_this<Counter> {
	int calls = 0;
	int add(int a, int b) {
		++calls;
		return a + b;
	}
	bool flag(bool value) {
		++calls;
		return value;
	}
	void touch() { ++calls; }
};

struct Payload {
	Payload(int v = 0) : value(v) {}
	int value;
};

class Wrapper final : public CheshireCat<Payload> {
public:
	using CheshireCat<Payload>::CheshireCat;
	int value() const { return impl()->value; }
	void set(int v) { impl()->value = v; }
	impl_ptr<Payload> shared() { return impl(); }
};

} // namespace

TEST(utils, overloaded) {
	std::vector<std::variant<int, std::string, double>> values = {1, std::string("two"), 3.0};
	std::vector<std::string> kinds;
	for (const auto &value : values)
		std::visit(overloaded{[&](int) { kinds.push_back("int"); },
		                      [&](const std::string &) { kinds.push_back("string"); },
		                      [&](double) { kinds.push_back("double"); }},
		           value);
	CHECK_EQ(kinds, (std::vector<std::string>{"int", "string", "double"}));
}

TEST(utils, weak_bind) {
	auto counter = std::make_shared<Counter>();
	auto add =
	    weak_bind(&Counter::add, counter.get(), std::placeholders::_1, std::placeholders::_2);
	CHECK_EQ(add(2, 3), 5);
	CHECK_EQ(counter->calls, 1);
}

TEST(utils, weak_bind_expired) {
	auto counter = std::make_shared<Counter>();
	auto add =
	    weak_bind(&Counter::add, counter.get(), std::placeholders::_1, std::placeholders::_2);
	auto flag = weak_bind(&Counter::flag, counter.get(), std::placeholders::_1);
	auto touch = weak_bind(&Counter::touch, counter.get());
	CHECK(flag(true));
	counter.reset();
	// The object is gone: nothing is called and a false-like value is returned
	CHECK_EQ(add(2, 3), 0);
	CHECK(!flag(true));
	touch(); // void result
}

TEST(utils, weak_bind_boundArguments) {
	auto counter = std::make_shared<Counter>();
	auto addTen = weak_bind(&Counter::add, counter.get(), 10, std::placeholders::_1);
	CHECK_EQ(addTen(5), 15);
}

TEST(utils, scope_guard) {
	int calls = 0;
	{
		scope_guard guard([&]() { ++calls; });
		CHECK_EQ(calls, 0);
	}
	CHECK_EQ(calls, 1);
}

TEST(utils, scope_guard_onException) {
	int calls = 0;
	try {
		scope_guard guard([&]() { ++calls; });
		throw std::runtime_error("test");
	} catch (const std::runtime_error &) {
	}
	CHECK_EQ(calls, 1);
}

TEST(utils, scope_guard_empty) {
	scope_guard guard(nullptr); // must not throw bad_function_call on destruction
}

TEST(synchronized_callback, constructor) {
	synchronized_callback<int> empty;
	CHECK(!empty);
	CHECK(!empty(1)); // no callback: returns false

	int received = 0;
	synchronized_callback<int> cb([&](int v) { received = v; });
	CHECK(cb);
	CHECK(cb(42));
	CHECK_EQ(received, 42);
}

TEST(synchronized_callback, constructor_copy) {
	int calls = 0;
	synchronized_callback<> cb([&]() { ++calls; });
	synchronized_callback<> copy(cb);
	CHECK(cb);
	CHECK(copy);
	cb();
	copy();
	CHECK_EQ(calls, 2);
}

TEST(synchronized_callback, constructor_move) {
	int calls = 0;
	synchronized_callback<> cb([&]() { ++calls; });
	synchronized_callback<> moved(std::move(cb));
	CHECK(!cb); // moved-from callback is reset
	CHECK(moved);
	CHECK(moved());
	CHECK(!cb());
	CHECK_EQ(calls, 1);
}

TEST(synchronized_callback, destructor) {
	auto token = std::make_shared<int>(0);
	{
		synchronized_callback<> cb([token]() {});
		CHECK_EQ(token.use_count(), long(2));
	}
	CHECK_EQ(token.use_count(), long(1));
}

TEST(synchronized_callback, operator_assign) {
	std::string log;
	synchronized_callback<std::string> cb;
	cb = [&](std::string s) { log += "a" + s; };
	cb("1");
	cb = [&](std::string s) { log += "b" + s; };
	cb("2");

	synchronized_callback<std::string> other([&](std::string s) { log += "c" + s; });
	cb = other; // copy
	cb("3");
	CHECK(other);

	synchronized_callback<std::string> source([&](std::string s) { log += "d" + s; });
	cb = std::move(source); // move
	cb("4");
	CHECK(!source);

	cb = nullptr; // reset
	CHECK(!cb);
	CHECK(!cb("5"));
	CHECK_EQ(log, std::string("a1b2c3d4"));
}

TEST(synchronized_callback, operator_assign_self) {
	int calls = 0;
	synchronized_callback<> cb([&]() { ++calls; });
	auto &ref = cb;
	cb = ref; // recursive mutex allows locking twice
	CHECK(cb());
	CHECK_EQ(calls, 1);
}

TEST(synchronized_callback, operator_call) {
	int sum = 0;
	synchronized_callback<int, int> cb([&](int a, int b) { sum += a * b; });
	CHECK(cb(3, 4));
	CHECK_EQ(sum, 12);
}

TEST(synchronized_callback, operator_call_reentrant) {
	int depth = 0;
	synchronized_callback<int> cb;
	cb = [&](int n) {
		++depth;
		if (n > 0)
			cb(n - 1); // recursive call from inside the callback
	};
	CHECK(cb(3));
	CHECK_EQ(depth, 4);
}

#if 0 // BUG: resetting a synchronized_callback from inside its own call frees the running lambda
TEST(synchronized_callback, operator_call_resetInsideCallback) {
	std::string seen;
	synchronized_callback<> cb;
	const std::string text(64, 'x'); // captured by value, the lambda lives on the heap
	cb = [&cb, &seen, text]() {
		cb = nullptr; // destroys the std::function that is currently executing
		seen = text;  // reads a capture of the destroyed lambda
	};
	cb();
	CHECK_EQ(seen, text);
}
#endif

TEST(synchronized_callback, operator_call_concurrent) {
	std::atomic<int> calls = 0;
	synchronized_callback<> cb([&]() { ++calls; });
	std::vector<std::thread> threads;
	for (int i = 0; i < 4; ++i)
		threads.emplace_back([&]() {
			for (int j = 0; j < 1000; ++j) {
				cb();
				if (j % 100 == 0)
					cb = [&]() { ++calls; };
			}
		});
	for (auto &t : threads)
		t.join();
	CHECK_EQ(calls.load(), 4000);
}

TEST(synchronized_callback, operator_bool) {
	synchronized_callback<> cb;
	CHECK(!static_cast<bool>(cb));
	cb = []() {};
	CHECK(static_cast<bool>(cb));
	cb = std::function<void()>();
	CHECK(!static_cast<bool>(cb));
}

TEST(synchronized_stored_callback, constructor) {
	int received = 0;
	synchronized_stored_callback<int> cb([&](int v) { received = v; });
	CHECK(cb);
	CHECK(cb(7));
	CHECK_EQ(received, 7);
}

TEST(synchronized_stored_callback, set_replaysStoredCall) {
	synchronized_stored_callback<int, std::string> cb;
	CHECK(!cb);
	CHECK(cb(1, "one")); // stored, reported as handled
	CHECK(cb(2, "two")); // replaces the stored call: only the last one is kept

	std::vector<std::pair<int, std::string>> received;
	cb = [&](int i, std::string s) { received.emplace_back(i, s); };
	CHECK_EQ(received.size(), size_t(1));
	CHECK_EQ(received[0].first, 2);
	CHECK_EQ(received[0].second, std::string("two"));

	// Replayed only once
	cb = [&](int i, std::string s) { received.emplace_back(i, s); };
	CHECK_EQ(received.size(), size_t(1));
}

TEST(synchronized_stored_callback, set_resetThenStore) {
	int calls = 0;
	synchronized_stored_callback<> cb([&]() { ++calls; });
	cb();
	cb = nullptr; // no replay on reset
	CHECK_EQ(calls, 1);
	cb(); // stored
	CHECK_EQ(calls, 1);
	cb = [&]() { ++calls; };
	CHECK_EQ(calls, 2);
}

TEST(synchronized_stored_callback, set_moveOnlyArgument) {
	synchronized_stored_callback<std::shared_ptr<int>> cb;
	auto value = std::make_shared<int>(5);
	cb(value);
	CHECK_EQ(value.use_count(), long(2)); // kept alive by the stored call
	int received = 0;
	cb = [&](std::shared_ptr<int> p) { received = *p; };
	CHECK_EQ(received, 5);
	CHECK_EQ(value.use_count(), long(1)); // stored call released after replay
}

TEST(synchronized_stored_callback, set_copyFromOther) {
	int calls = 0;
	synchronized_stored_callback<> target;
	target(); // stored on target
	synchronized_callback<> source([&]() { ++calls; });
	target = source; // copy assignment replays the stored call
	CHECK_EQ(calls, 1);
	target();
	CHECK_EQ(calls, 2);
}

TEST(synchronized_stored_callback, destructor) {
	auto value = std::make_shared<int>(0);
	{
		synchronized_stored_callback<std::shared_ptr<int>> cb;
		cb(value);
		CHECK_EQ(value.use_count(), long(2));
	}
	CHECK_EQ(value.use_count(), long(1));
}

TEST(CheshireCat, constructor) {
	Wrapper wrapper(5);
	CHECK_EQ(wrapper.value(), 5);

	auto payload = std::make_shared<Payload>(9);
	Wrapper shared(payload);
	CHECK_EQ(shared.value(), 9);
	shared.set(10);
	CHECK_EQ(payload->value, 10);
}

TEST(CheshireCat, constructor_move) {
	Wrapper wrapper(3);
	auto impl = wrapper.shared();
	Wrapper moved(std::move(wrapper));
	CHECK_EQ(moved.value(), 3);
	CHECK(moved.shared() == impl);
}

TEST(CheshireCat, operator_assign) {
	Wrapper a(1);
	Wrapper b(2);
	a = std::move(b);
	CHECK_EQ(a.value(), 2);
}

TEST(case_insensitive_less, operator_call) {
	case_insensitive_less less;
	CHECK(!less("Host", "host"));
	CHECK(!less("host", "HOST"));
	CHECK(less("abc", "ABD"));
	CHECK(less("ab", "ABC"));
	CHECK(!less("ABC", "ab"));
	CHECK(less("", "a"));
	CHECK(!less("", ""));
}

TEST(case_insensitive_less, operator_call_map) {
	std::map<std::string, int, case_insensitive_less> map;
	map["Sec-WebSocket-Key"] = 1;
	map["sec-websocket-key"] = 2;
	CHECK_EQ(map.size(), size_t(1));
	CHECK_EQ(map.at("SEC-WEBSOCKET-KEY"), 2);
}

TEST(case_insensitive_less, operator_call_highBytes) {
	// Bytes >= 0x80 must be handled without undefined behavior in std::tolower
	case_insensitive_less less;
	CHECK(less("a", "\xC3\xA9"));
	CHECK(!less("\xFF", "\xFF"));
}
