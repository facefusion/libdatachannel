/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/message.hpp"
#include "rtc/rtc.h"

using namespace rtc;

namespace {

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

} // namespace

TEST(message, make_message) {
	auto reliability = std::make_shared<Reliability>();
	auto message = make_message(size_t(5), Message::Control, 42, reliability);
	CHECK(message != nullptr);
	CHECK_EQ(message->size(), size_t(5));
	CHECK_EQ(*message, binary(5, byte(0)));
	CHECK_EQ(message->type, Message::Control);
	CHECK_EQ(message->stream, 42u);
	CHECK(message->reliability == reliability);
	CHECK(message->frameInfo == nullptr);
}

TEST(message, make_message_sizeDefaults) {
	auto message = make_message(size_t(0));
	CHECK(message->empty());
	CHECK_EQ(message->type, Message::Binary);
	CHECK_EQ(message->stream, 0u);
	CHECK(message->reliability == nullptr);
}

TEST(message, make_message_binary) {
	auto reliability = std::make_shared<Reliability>();
	auto message = make_message(bytes({1, 2, 3}), Message::String, 7, reliability);
	CHECK_EQ(*message, bytes({1, 2, 3}));
	CHECK_EQ(message->type, Message::String);
	CHECK_EQ(message->stream, 7u);
	CHECK(message->reliability == reliability);
}

TEST(message, make_message_binaryWithFrameInfo) {
	auto frameInfo = std::make_shared<FrameInfo>(uint32_t(1234));
	auto message = make_message(bytes({9, 8}), frameInfo);
	CHECK_EQ(*message, bytes({9, 8}));
	CHECK_EQ(message->type, Message::Binary);
	CHECK(message->frameInfo == frameInfo);
	CHECK_EQ(message->frameInfo->timestamp, uint32_t(1234));
}

TEST(message, make_message_iterators) {
	auto data = bytes({4, 5, 6});
	auto message = make_message(data.begin(), data.end(), Message::Control, 3);
	CHECK_EQ(*message, data);
	CHECK_EQ(message->type, Message::Control);
	CHECK_EQ(message->stream, 3u);
}

TEST(message, make_message_copyOrig) {
	auto orig =
	    make_message(bytes({1, 2, 3, 4}), Message::Control, 5, std::make_shared<Reliability>());
	orig->frameInfo = std::make_shared<FrameInfo>(uint32_t(1));

	auto truncated = make_message(size_t(2), orig);
	CHECK_EQ(*truncated, bytes({1, 2}));
	CHECK_EQ(truncated->type, Message::Control);
	CHECK_EQ(truncated->stream, 5u);
	CHECK(truncated->reliability == orig->reliability);
	CHECK(truncated->frameInfo == orig->frameInfo);

	auto extended = make_message(size_t(6), orig);
	CHECK_EQ(*extended, bytes({1, 2, 3, 4, 0, 0}));

	auto empty = make_message(size_t(0), orig);
	CHECK(empty->empty());
	// The original is untouched
	CHECK_EQ(*orig, bytes({1, 2, 3, 4}));
}

TEST(message, make_message_nullOrig) { CHECK(make_message(size_t(10), message_ptr()) == nullptr); }

TEST(message, make_message_variant) {
	auto fromBinary = make_message(message_variant(bytes({0, 255})));
	CHECK_EQ(fromBinary->type, Message::Binary);
	CHECK_EQ(*fromBinary, bytes({0, 255}));

	auto fromString = make_message(message_variant(string("hi\0x", 4)));
	CHECK_EQ(fromString->type, Message::String);
	CHECK_EQ(*fromString, bytes({'h', 'i', 0, 'x'}));

	auto fromEmptyString = make_message(message_variant(string()));
	CHECK_EQ(fromEmptyString->type, Message::String);
	CHECK(fromEmptyString->empty());
}

#if RTC_ENABLE_MEDIA

TEST(message, make_message_from_opaque_ptr) {
	std::byte data[] = {byte(1), byte(2), byte(3)};
	rtcMessage *opaque = reinterpret_cast<rtcMessage *>(new Message(data, data + 3));
	auto message = make_message_from_opaque_ptr(std::move(opaque));
	CHECK(message != nullptr);
	CHECK_EQ(*message, bytes({1, 2, 3}));
	CHECK_EQ(message->type, Message::Binary);
	CHECK_EQ(message.use_count(), long(1));
}

#endif

TEST(message, to_variant) {
	Message text(bytes({'a', 'b', 'c'}), Message::String);
	auto variant = to_variant(std::move(text));
	CHECK(std::holds_alternative<string>(variant));
	CHECK_EQ(std::get<string>(variant), string("abc"));

	Message data(bytes({1, 2}), Message::Binary);
	auto binaryVariant = to_variant(std::move(data));
	CHECK(std::holds_alternative<binary>(binaryVariant));
	CHECK_EQ(std::get<binary>(binaryVariant), bytes({1, 2}));

	// Control messages are returned as binary too
	Message control(bytes({7}), Message::Control);
	auto controlVariant = to_variant(std::move(control));
	CHECK(std::holds_alternative<binary>(controlVariant));
}

TEST(message, to_variant_const) {
	const Message text(bytes({'x', 0, 'y'}), Message::String);
	auto variant = to_variant(text);
	CHECK_EQ(std::get<string>(variant), string("x\0y", 3));
	CHECK_EQ(text.size(), size_t(3));

	const Message data(bytes({5}), Message::Binary);
	auto binaryVariant = to_variant(data);
	CHECK_EQ(std::get<binary>(binaryVariant), bytes({5}));
	CHECK_EQ(data.size(), size_t(1));

	const Message empty(size_t(0), Message::String);
	auto emptyVariant = to_variant(empty);
	CHECK_EQ(std::get<string>(emptyVariant), string());
}
