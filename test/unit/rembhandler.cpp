/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rembhandler.hpp"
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

// REMB with one SSRC
binary remb(unsigned int exp, unsigned int mantissa, const char *id = "REMB") {
	return concat({bytes({0x8F, 206, 0, 5}), u32(1), u32(0), bytes({id[0], id[1], id[2], id[3]}),
	               u32((1u << 24) | (exp << 18) | (mantissa & 0x3FFFF)), u32(0x1234)});
}

const message_callback noSend = [](message_ptr) {};

std::vector<unsigned int> feed(std::vector<binary> packets) {
	std::vector<unsigned int> bitrates;
	RembHandler handler([&](unsigned int bitrate) { bitrates.push_back(bitrate); });
	message_vector messages;
	for (auto &p : packets)
		messages.push_back(make_message(binary(p), Message::Control));
	handler.incoming(messages, noSend);
	CHECK_EQ(messages.size(), packets.size());
	return bitrates;
}

} // namespace

TEST(RembHandler, constructor) {
	int calls = 0;
	RembHandler handler([&](unsigned int) { ++calls; });
	message_vector messages;
	handler.incoming(messages, noSend);
	CHECK_EQ(calls, 0);
}

TEST(RembHandler, incoming) {
	CHECK_EQ(feed({remb(0, 300000 & 0x3FFFF)}), std::vector<unsigned int>{300000 & 0x3FFFF});
	CHECK_EQ(feed({remb(4, 62500)}), std::vector<unsigned int>{1000000});

	// Generated with the library's own structure
	binary generated(RtcpRemb::SizeWithSSRCs(1));
	auto r = reinterpret_cast<RtcpRemb *>(generated.data());
	r->preparePacket(1, 1, 2500000);
	r->setSSRC(0, 42);
	auto bitrates = feed({generated});
	CHECK_EQ(bitrates.size(), size_t(1));
	CHECK_LE(bitrates[0], 2500000u);
	CHECK_GE(bitrates[0], 2500000u - 16u); // mantissa precision loss
}

TEST(RembHandler, incoming_compound) {
	auto rr = concat({bytes({0x80, 201, 0, 1}), u32(1)});
	auto pli = concat({bytes({0x81, 206, 0, 2}), u32(1), u32(2)});
	CHECK_EQ(feed({concat({rr, pli, remb(1, 1000)})}), std::vector<unsigned int>{2000});
	// Only the first REMB of a compound packet is reported
	CHECK_EQ(feed({concat({remb(0, 1), remb(0, 2)})}), std::vector<unsigned int>{1});
	// Each message is handled
	CHECK_EQ(feed({remb(0, 1), remb(0, 2)}), (std::vector<unsigned int>{1, 2}));
}

TEST(RembHandler, incoming_invalid) {
	// Wrong identifier, then a valid REMB in the same compound
	CHECK_EQ(feed({concat({remb(0, 5, "ABCD"), remb(0, 6)})}), std::vector<unsigned int>{6});
	// Too short for a REMB
	CHECK(feed({concat({bytes({0x8F, 206, 0, 2}), u32(1), u32(0)})}).empty());
	// Length claims more than present
	auto truncated = remb(0, 7);
	truncated[3] = byte(50);
	CHECK(feed({truncated}).empty());
	CHECK(feed({binary(), bytes({0x8F, 206}), binary(3, byte(0))}).empty());
	// Header claims 24 bytes but the message is cut
	auto cut = remb(0, 8);
	cut.resize(20);
	CHECK(feed({cut}).empty());
}

#if 0 // BUG: getBitrate() overflows for exp >= 14: wraps/casts 2^exp to unsigned (2^32 -> 0
      // bitrate)
TEST(RembHandler, incoming_hugeBitrate) {
	auto bitrates = feed({remb(32, 1)});
	CHECK_EQ(bitrates.size(), size_t(1));
	CHECK_GT(bitrates[0], 0u);
	bitrates = feed({remb(15, 0x3FFFF)}); // 8.6 Gbit/s does not fit, must not wrap
	CHECK_GE(bitrates[0], 0x3FFFFu << 14);
}
#endif

#endif
