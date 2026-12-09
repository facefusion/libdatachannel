/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtcpapphandler.hpp"
#include "rtc/rtp.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

binary concat(std::initializer_list<binary> parts) {
	binary result;
	for (const auto &p : parts)
		result.insert(result.end(), p.begin(), p.end());
	return result;
}

binary u32(uint32_t v) {
	return bytes({int(v >> 24), int((v >> 16) & 0xFF), int((v >> 8) & 0xFF), int(v & 0xFF)});
}

binary app(int subtype, const char *name, const binary &data) {
	int words = int(2 + data.size() / 4);
	return concat({bytes({0x80 | subtype, 204, words >> 8, words & 0xFF}), u32(0xABCD),
	               bytes({name[0], name[1], name[2], name[3]}), data});
}

struct Received {
	RtcpAppName name;
	uint8_t subtype;
	binary data;
};

const message_callback noSend = [](message_ptr) {};

std::vector<Received> feed(std::vector<binary> packets) {
	std::vector<Received> received;
	RtcpAppHandler handler([&](const RtcpAppName name, uint8_t subtype, binary data) {
		received.push_back({name, subtype, std::move(data)});
	});
	message_vector messages;
	for (auto &p : packets)
		messages.push_back(make_message(binary(p), Message::Control));
	handler.incoming(messages, noSend);
	CHECK_EQ(messages.size(), packets.size());
	return received;
}

} // namespace

TEST(RtcpAppHandler, constructor) {
	int calls = 0;
	RtcpAppHandler handler([&](const RtcpAppName, uint8_t, binary) { ++calls; });
	message_vector messages;
	handler.incoming(messages, noSend);
	CHECK_EQ(calls, 0);
}

TEST(RtcpAppHandler, incoming) {
	auto received = feed({app(5, "TEST", bytes({1, 2, 3, 4, 5, 6, 7, 8}))});
	CHECK_EQ(received.size(), size_t(1));
	CHECK(received[0].name == (RtcpAppName{'T', 'E', 'S', 'T'}));
	CHECK_EQ(received[0].subtype, uint8_t(5));
	CHECK_EQ(received[0].data, bytes({1, 2, 3, 4, 5, 6, 7, 8}));
}

TEST(RtcpAppHandler, incoming_generated) {
	const binary data = bytes({9, 8, 7, 6});
	binary packet(RtcpApp::SizeWithData(data.size()));
	auto a = reinterpret_cast<RtcpApp *>(packet.data());
	a->preparePacket(77, RtcpAppName{'a', 'b', 'c', 'd'}, 31, data.size());
	std::copy(data.begin(), data.end(), packet.begin() + RtcpApp::SizeWithData(0));
	auto received = feed({packet});
	CHECK_EQ(received.size(), size_t(1));
	CHECK_EQ(received[0].subtype, uint8_t(31));
	CHECK_EQ(received[0].data, data);
}

TEST(RtcpAppHandler, incoming_emptyDataAndCompound) {
	auto rr = concat({bytes({0x80, 201, 0, 1}), u32(1)});
	auto received = feed({concat({rr, app(0, "AAAA", {}), app(1, "BBBB", bytes({1, 2, 3, 4}))})});
	CHECK_EQ(received.size(), size_t(2));
	CHECK(received[0].data.empty());
	CHECK(received[1].name == (RtcpAppName{'B', 'B', 'B', 'B'}));
	CHECK_EQ(received[1].data, bytes({1, 2, 3, 4}));
}

TEST(RtcpAppHandler, incoming_malformed) {
	// Too short for SSRC + name
	CHECK(feed({concat({bytes({0x80, 204, 0, 1}), u32(1)})}).empty());
	// Length claims more than present
	auto truncated = app(0, "TEST", bytes({1, 2, 3, 4}));
	truncated[3] = byte(100);
	CHECK(feed({truncated}).empty());
	auto huge = app(0, "TEST", {});
	huge[2] = byte(0xFF);
	huge[3] = byte(0xFF);
	CHECK(feed({huge}).empty());
	CHECK(feed({binary(), bytes({0x80, 204, 0}), binary(3, byte(0))}).empty());
	// A short APP stops parsing of the compound packet
	CHECK(feed({concat({bytes({0x80, 204, 0, 1}), u32(1), app(0, "TEST", {})})}).empty());
}

#endif
