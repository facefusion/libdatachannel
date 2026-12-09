/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Minimal self-registering unit test framework.
 *
 * Every source file src/<path>.cpp has a matching test file test/unit/<path>.cpp.
 * Every function or method defined in the source file has at least one test named
 * after it: TEST(Class, method) or, for free functions, TEST(<file stem>, function).
 * Further cases for the same method append a suffix: TEST(Class, method_whenEmpty).
 * Constructors are named "constructor", destructors "destructor", operators
 * "operator_<name>" (see test/unit/tools/test_map.py).
 */

#ifndef RTC_UNIT_TEST_HPP
#define RTC_UNIT_TEST_HPP

#include <cstddef>
#include <functional>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace unit {

struct Failure : std::runtime_error {
	using std::runtime_error::runtime_error;
};

struct Case {
	std::string suite;
	std::string name;
	std::function<void()> function;
	std::string file;
	int line;
};

inline std::vector<Case> &registry() {
	static std::vector<Case> cases;
	return cases;
}

struct Registrar {
	Registrar(const char *suite, const char *name, void (*function)(), const char *file, int line) {
		registry().push_back({suite, name, function, file, line});
	}
};

template <typename T, typename = void> struct is_streamable : std::false_type {};
template <typename T>
struct is_streamable<
    T, std::void_t<decltype(std::declval<std::ostream &>() << std::declval<const T &>())>>
    : std::true_type {};

template <typename T, typename = void> struct is_iterable : std::false_type {};
template <typename T>
struct is_iterable<T, std::void_t<decltype(std::begin(std::declval<const T &>())),
                                  decltype(std::end(std::declval<const T &>()))>> : std::true_type {
};

template <typename T> std::string show(const T &value) {
	std::ostringstream out;
	if constexpr (std::is_same_v<T, std::byte>) {
		out << "0x" << std::hex << std::setw(2) << std::setfill('0') << std::to_integer<int>(value);
	} else if constexpr (std::is_same_v<T, bool>) {
		out << (value ? "true" : "false");
	} else if constexpr (std::is_same_v<T, std::nullptr_t>) {
		out << "nullptr";
	} else if constexpr (std::is_enum_v<T>) {
		out << static_cast<long long>(value);
	} else if constexpr (std::is_same_v<T, char> || std::is_same_v<T, signed char> ||
	                     std::is_same_v<T, unsigned char>) {
		out << static_cast<int>(value);
	} else if constexpr (is_streamable<T>::value) {
		out << value;
	} else if constexpr (is_iterable<T>::value) {
		out << "{";
		size_t count = 0;
		for (const auto &element : value) {
			if (count > 0)
				out << ", ";
			if (++count > 32) {
				out << "...";
				break;
			}
			out << show(element);
		}
		out << "}";
	} else {
		out << "<unprintable>";
	}
	return out.str();
}

template <typename T> std::string show(const std::optional<T> &value) {
	return value ? "optional(" + show(*value) + ")" : "nullopt";
}

[[noreturn]] inline void fail(const char *file, int line, const std::string &message) {
	std::ostringstream out;
	out << file << ":" << line << ": " << message;
	throw Failure(out.str());
}

template <typename A, typename B>
void compare(bool result, const A &a, const B &b, const char *op, const char *expressionA,
             const char *expressionB, const char *file, int line) {
	if (!result)
		fail(file, line,
		     std::string("expected ") + expressionA + " " + op + " " + expressionB + ", got " +
		         show(a) + " vs " + show(b));
}

} // namespace unit

#define UNIT_CONCAT_INNER(a, b) a##b
#define UNIT_CONCAT(a, b) UNIT_CONCAT_INNER(a, b)

#define TEST(Suite, Name)                                                                          \
	static void unit_test_##Suite##_##Name();                                                      \
	static const ::unit::Registrar unit_registrar_##Suite##_##Name(                                \
	    #Suite, #Name, &unit_test_##Suite##_##Name, __FILE__, __LINE__);                           \
	static void unit_test_##Suite##_##Name()

#define FAIL(message) ::unit::fail(__FILE__, __LINE__, (message))

#define CHECK(condition)                                                                           \
	do {                                                                                           \
		if (!(condition))                                                                          \
			::unit::fail(__FILE__, __LINE__, "expected " #condition);                              \
	} while (0)

#define UNIT_COMPARE(a, b, op)                                                                     \
	do {                                                                                           \
		const auto &unit_a = (a);                                                                  \
		const auto &unit_b = (b);                                                                  \
		::unit::compare(static_cast<bool>(unit_a op unit_b), unit_a, unit_b, #op, #a, #b,          \
		                __FILE__, __LINE__);                                                       \
	} while (0)

#define CHECK_EQ(a, b) UNIT_COMPARE(a, b, ==)
#define CHECK_NE(a, b) UNIT_COMPARE(a, b, !=)
#define CHECK_LT(a, b) UNIT_COMPARE(a, b, <)
#define CHECK_LE(a, b) UNIT_COMPARE(a, b, <=)
#define CHECK_GT(a, b) UNIT_COMPARE(a, b, >)
#define CHECK_GE(a, b) UNIT_COMPARE(a, b, >=)

#define CHECK_THROWS_AS(expression, Exception)                                                     \
	do {                                                                                           \
		bool unit_thrown = false;                                                                  \
		try {                                                                                      \
			(void)(expression);                                                                    \
		} catch (const Exception &) {                                                              \
			unit_thrown = true;                                                                    \
		} catch (...) {                                                                            \
			::unit::fail(__FILE__, __LINE__,                                                       \
			             "expected " #expression " to throw " #Exception ", threw another type");  \
		}                                                                                          \
		if (!unit_thrown)                                                                          \
			::unit::fail(__FILE__, __LINE__, "expected " #expression " to throw " #Exception);     \
	} while (0)

#define CHECK_THROWS(expression) CHECK_THROWS_AS(expression, std::exception)

#define CHECK_NOTHROW(expression)                                                                  \
	do {                                                                                           \
		try {                                                                                      \
			(void)(expression);                                                                    \
		} catch (const std::exception &unit_e) {                                                   \
			::unit::fail(__FILE__, __LINE__,                                                       \
			             std::string("expected " #expression " not to throw, threw: ") +           \
			                 unit_e.what());                                                       \
		}                                                                                          \
	} while (0)

#endif
