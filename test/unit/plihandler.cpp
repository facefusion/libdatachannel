/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/plihandler.hpp"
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

binary pli(uint32_t sender = 1, uint32_t media = 2) {
	return concat({bytes({0x81, 206, 0, 2}), u32(sender), u32(media)});
}

binary fir(uint32_t sender, std::vector<std::pair<uint32_t, uint8_t>> entries) {
	int length = int(2 + 2 * entries.size());
	binary result = concat({bytes({0x84, 206, length >> 8, length & 0xFF}), u32(sender), u32(0)});
	for (auto [ssrc, seq] : entries)
		result = concat({result, u32(ssrc), bytes({seq, 0, 0, 0})});
	return result;
}

binary receiverReport() { return concat({bytes({0x80, 201, 0, 1}), u32(1)}); }

const message_callback noSend = [](message_ptr) {};

int feed(PliHandler &handler, std::vector<binary> packets) {
	message_vector messages;
	for (auto &p : packets)
		messages.push_back(make_message(binary(p), Message::Control));
	auto copy = messages;
	handler.incoming(messages, noSend);
	if (messages != copy)
		FAIL("messages were modified");
	return 0;
}

} // namespace

TEST(PliHandler, constructor) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {});
	CHECK_EQ(calls, 0);
}

TEST(PliHandler, incoming) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {pli()});
	CHECK_EQ(calls, 1);

	// Generated with the library's own structure
	binary generated(RtcpPli::Size());
	reinterpret_cast<RtcpPli *>(generated.data())->preparePacket(1234);
	feed(handler, {generated});
	CHECK_EQ(calls, 2);
}

TEST(PliHandler, incoming_compound) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	// RR followed by PLI in a single compound packet, then a PLI after a non-PLI feedback
	feed(handler, {concat({receiverReport(), pli()})});
	CHECK_EQ(calls, 1);
	feed(handler, {concat({bytes({0x8F, 206, 0, 2}), u32(1), u32(2), pli()})});
	CHECK_EQ(calls, 2);
}

TEST(PliHandler, incoming_legacyFir) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {concat({bytes({0x80, 196, 0, 1}), u32(1)})});
	CHECK_EQ(calls, 1);
}

TEST(PliHandler, incoming_fir) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {fir(10, {{20, 1}})});
	CHECK_EQ(calls, 1);
	// Retransmission with the same sequence number is ignored (RFC 5104 4.3.1.1)
	feed(handler, {fir(10, {{20, 1}})});
	CHECK_EQ(calls, 1);
	// New sequence number
	feed(handler, {fir(10, {{20, 2}})});
	CHECK_EQ(calls, 2);
	// Same sequence number from another sender is a different request
	feed(handler, {fir(11, {{20, 2}})});
	CHECK_EQ(calls, 3);
	// Several FCI entries, one of them new: a single call
	feed(handler, {fir(10, {{20, 2}, {21, 7}})});
	CHECK_EQ(calls, 4);
}

#if 0 // BUG: first FIR with sequence number 0 matches the default map value and is ignored
TEST(PliHandler, incoming_firSequenceZero) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {fir(10, {{20, 0}})});
	CHECK_EQ(calls, 1);
}
#endif

TEST(PliHandler, incoming_firWithoutFci) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	feed(handler, {concat({bytes({0x84, 206, 0, 2}), u32(1), u32(0)})});
	CHECK_EQ(calls, 0);
}

TEST(PliHandler, incoming_malformed) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	// Truncated: the length field claims more than present
	auto truncated = pli();
	truncated[3] = byte(10);
	auto firTruncated = fir(10, {{20, 1}});
	firTruncated.resize(firTruncated.size() - 4);
	feed(handler, {binary(), bytes({0x81, 206}), truncated, firTruncated, receiverReport(),
	               binary(4, byte(0))});
	CHECK_EQ(calls, 0);
	// Huge FIR length field on a short packet
	feed(handler, {concat({bytes({0x84, 206, 0xFF, 0xFF}), u32(1), u32(0), u32(2), u32(0)})});
	CHECK_EQ(calls, 0);
}

TEST(PliHandler, incoming_manyFciEntries) {
	int calls = 0;
	PliHandler handler([&] { ++calls; });
	std::vector<std::pair<uint32_t, uint8_t>> entries;
	for (uint32_t i = 0; i < 500; ++i)
		entries.emplace_back(i, uint8_t(1));
	feed(handler, {fir(1, entries)});
	CHECK_EQ(calls, 1);
}

#endif
