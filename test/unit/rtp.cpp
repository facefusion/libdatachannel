/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtp.hpp"

#include <chrono>
#include <cstring>
#include <limits>
#include <stdexcept>

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

using namespace rtc;

namespace {

using Bytes = std::vector<uint8_t>;

template <typename T> T *as(Bytes &buffer) { return reinterpret_cast<T *>(buffer.data()); }

template <typename T> const T *asConst(const Bytes &buffer) {
	return reinterpret_cast<const T *>(buffer.data());
}

uint16_t be16(const Bytes &buffer, size_t offset) {
	return uint16_t((buffer[offset] << 8) | buffer[offset + 1]);
}

uint32_t be32(const Bytes &buffer, size_t offset) {
	return (uint32_t(buffer[offset]) << 24) | (uint32_t(buffer[offset + 1]) << 16) |
	       (uint32_t(buffer[offset + 2]) << 8) | uint32_t(buffer[offset + 3]);
}

ptrdiff_t offsetIn(const Bytes &buffer, const void *pointer) {
	return reinterpret_cast<const uint8_t *>(pointer) - buffer.data();
}

binary toBinary(const Bytes &buffer) {
	binary result(buffer.size());
	std::memcpy(result.data(), buffer.data(), buffer.size());
	return result;
}

// V=2 P=1 X=1 CC=2, M=1 PT=96, seq 0x1234, ts 0xDEADBEEF, ssrc 0x01020304, 2 CSRCs
Bytes rtpWithCsrcs() {
	return {0xB2, 0xE0, 0x12, 0x34, 0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02,
	        0x03, 0x04, 0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x22, 0x22};
}

// V=2 X=1 CC=1, PT=96, one-byte extension profile with 1 word, 3 bytes payload
Bytes rtpWithExtension() {
	return {0x91, 0x60, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02,
	        0x0A, 0x0B, 0x0C, 0x0D, 0x33, 0x33, 0x33, 0x33, // CSRC
	        0xBE, 0xDE, 0x00, 0x01,                         // extension header, length 1 word
	        0x10, 0x7F, 0x00, 0x00,                         // extension body
	        0xAA, 0xBB, 0xCC};                              // payload
}

// RTP header with PT=97 (RTX), seq 0x1000, ssrc 0x0BADF00D, OSN 0x0042, payload "abcd"
Bytes rtxPacket() {
	return {0x80, 0xE1, 0x10, 0x00, 0x00, 0x00, 0x00, 0x09, 0x0B,
	        0xAD, 0xF0, 0x0D, 0x00, 0x42, 'a',  'b',  'c',  'd'};
}

} // namespace

// IsRtcp

TEST(rtp, IsRtcp) {
	binary rr = toBinary({0x81, 0xC9, 0x00, 0x07, 0x00, 0x00, 0x00, 0x01});
	CHECK(IsRtcp(rr));
	binary rtp = toBinary({0x80, 0x60, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01});
	CHECK(!IsRtcp(rtp));
}

TEST(rtp, IsRtcp_payloadTypeBoundaries) {
	auto withPt = [](uint8_t secondByte) {
		return toBinary({0x80, secondByte, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00});
	};
	CHECK(!IsRtcp(withPt(63)));
	CHECK(IsRtcp(withPt(64)));
	CHECK(IsRtcp(withPt(95)));
	CHECK(!IsRtcp(withPt(96)));
	// Marker bit is masked off: 0x80 | 72 is still RTCP (SR = 200)
	CHECK(IsRtcp(withPt(200)));
	CHECK(!IsRtcp(withPt(0x80 | 96)));
}

TEST(rtp, IsRtcp_tooShort) {
	CHECK(!IsRtcp(binary{}));
	CHECK(!IsRtcp(toBinary({0x81, 0xC9, 0x00, 0x07, 0x00, 0x00, 0x00})));
}

// RtpHeader

TEST(RtpHeader, version) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(int(as<RtpHeader>(buffer)->version()), 2);
	buffer[0] = 0x40;
	CHECK_EQ(int(as<RtpHeader>(buffer)->version()), 1);
}

TEST(RtpHeader, padding) {
	auto buffer = rtpWithCsrcs();
	CHECK(as<RtpHeader>(buffer)->padding());
	buffer[0] = 0x80;
	CHECK(!as<RtpHeader>(buffer)->padding());
}

TEST(RtpHeader, extension) {
	auto buffer = rtpWithCsrcs();
	CHECK(as<RtpHeader>(buffer)->extension());
	buffer[0] = 0xA2;
	CHECK(!as<RtpHeader>(buffer)->extension());
}

TEST(RtpHeader, csrcCount) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(int(as<RtpHeader>(buffer)->csrcCount()), 2);
	buffer[0] = 0x8F;
	CHECK_EQ(int(as<RtpHeader>(buffer)->csrcCount()), 15);
}

TEST(RtpHeader, marker) {
	auto buffer = rtpWithCsrcs();
	// marker() returns the raw masked bit, not 0/1
	CHECK_EQ(int(as<RtpHeader>(buffer)->marker()), 0x80);
	buffer[1] = 0x60;
	CHECK_EQ(int(as<RtpHeader>(buffer)->marker()), 0);
}

TEST(RtpHeader, payloadType) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(int(as<RtpHeader>(buffer)->payloadType()), 96);
	buffer[1] = 0xFF;
	CHECK_EQ(int(as<RtpHeader>(buffer)->payloadType()), 127);
}

TEST(RtpHeader, seqNumber) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(as<RtpHeader>(buffer)->seqNumber(), uint16_t(0x1234));
}

TEST(RtpHeader, timestamp) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(as<RtpHeader>(buffer)->timestamp(), uint32_t(0xDEADBEEF));
}

TEST(RtpHeader, ssrc) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(as<RtpHeader>(buffer)->ssrc(), uint32_t(0x01020304));
}

TEST(RtpHeader, getSize) {
	auto buffer = rtpWithCsrcs();
	CHECK_EQ(as<RtpHeader>(buffer)->getSize(), size_t(20));
	buffer[0] = 0x80;
	CHECK_EQ(as<RtpHeader>(buffer)->getSize(), size_t(12));
	buffer[0] = 0x8F;
	CHECK_EQ(as<RtpHeader>(buffer)->getSize(), size_t(72));
}

TEST(RtpHeader, getSize_totalSize) {
	auto buffer = rtpWithCsrcs();
	const auto *header = as<RtpHeader>(buffer);
	CHECK_EQ(header->getSize(20), size_t(20));
	CHECK_EQ(header->getSize(1000), size_t(20));
	CHECK_THROWS_AS(header->getSize(19), std::out_of_range);
	CHECK_THROWS_AS(header->getSize(0), std::out_of_range);
}

TEST(RtpHeader, getSize_csrcCountLargerThanBuffer) {
	Bytes buffer = {0x8F, 0x60, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01};
	const auto *header = as<RtpHeader>(buffer);
	CHECK_THROWS_AS(header->getSize(buffer.size()), std::out_of_range);
	CHECK_THROWS_AS(header->getBodySize(buffer.size()), std::out_of_range);
	CHECK_THROWS_AS(header->getBody(buffer.size()), std::out_of_range);
}

TEST(RtpHeader, getExtensionHeader) {
	auto buffer = rtpWithExtension();
	auto *header = as<RtpHeader>(buffer);
	auto *extension = header->getExtensionHeader(buffer.size());
	CHECK(extension != nullptr);
	CHECK_EQ(offsetIn(buffer, extension), ptrdiff_t(16));
	CHECK_EQ(extension->profileSpecificId(), uint16_t(0xBEDE));

	const auto *constHeader = asConst<RtpHeader>(buffer);
	const auto *constExtension = constHeader->getExtensionHeader(buffer.size());
	CHECK_EQ(offsetIn(buffer, constExtension), ptrdiff_t(16));
}

TEST(RtpHeader, getExtensionHeader_noExtension) {
	auto buffer = rtpWithExtension();
	buffer[0] = 0x81;
	CHECK(as<RtpHeader>(buffer)->getExtensionHeader(buffer.size()) == nullptr);
	CHECK(asConst<RtpHeader>(buffer)->getExtensionHeader(buffer.size()) == nullptr);
	CHECK_EQ(as<RtpHeader>(buffer)->getExtensionHeaderSize(buffer.size()), size_t(0));
}

TEST(RtpHeader, getExtensionHeader_truncated) {
	auto buffer = rtpWithExtension();
	auto *header = as<RtpHeader>(buffer);
	const auto *constHeader = asConst<RtpHeader>(buffer);
	// Room for the fixed header and CSRC but not the 4-byte extension header
	for (size_t size : {16, 17, 18, 19}) {
		CHECK_THROWS_AS(header->getExtensionHeader(size), std::out_of_range);
		CHECK_THROWS_AS(constHeader->getExtensionHeader(size), std::out_of_range);
	}
	CHECK_THROWS_AS(header->getExtensionHeader(15), std::out_of_range);
	CHECK_THROWS_AS(constHeader->getExtensionHeader(15), std::out_of_range);
	CHECK(header->getExtensionHeader(20) != nullptr);
}

TEST(RtpHeader, getExtensionHeaderSize) {
	auto buffer = rtpWithExtension();
	CHECK_EQ(as<RtpHeader>(buffer)->getExtensionHeaderSize(buffer.size()), size_t(8));
}

TEST(RtpHeader, getExtensionHeaderSize_lengthPastEnd) {
	// The extension length field is not checked against totalSize here: the value is returned
	// as is, and only getBodySize() detects the inconsistency.
	auto buffer = rtpWithExtension();
	buffer[18] = 0xFF;
	buffer[19] = 0xFF;
	CHECK_EQ(as<RtpHeader>(buffer)->getExtensionHeaderSize(buffer.size()), size_t(4 + 0xFFFF * 4));
}

TEST(RtpHeader, getBody) {
	auto buffer = rtpWithExtension();
	auto *header = as<RtpHeader>(buffer);
	CHECK_EQ(offsetIn(buffer, header->getBody(buffer.size())), ptrdiff_t(24));
	CHECK_EQ(offsetIn(buffer, asConst<RtpHeader>(buffer)->getBody(buffer.size())), ptrdiff_t(24));
	CHECK_EQ(uint8_t(header->getBody(buffer.size())[0]), uint8_t(0xAA));

	auto plain = rtpWithCsrcs();
	plain[0] = 0x82; // no extension
	CHECK_EQ(offsetIn(plain, as<RtpHeader>(plain)->getBody(plain.size())), ptrdiff_t(20));
}

TEST(RtpHeader, getBody_truncated) {
	auto buffer = rtpWithExtension();
	CHECK_THROWS_AS(as<RtpHeader>(buffer)->getBody(15), std::out_of_range);
	CHECK_THROWS_AS(asConst<RtpHeader>(buffer)->getBody(15), std::out_of_range);
	CHECK_THROWS_AS(as<RtpHeader>(buffer)->getBody(18), std::out_of_range);
}

TEST(RtpHeader, getBody_extensionLengthPastEnd) {
	// getBody(totalSize) does not check the extension body length against totalSize: it returns
	// a pointer beyond the buffer (no read happens). getBodySize() throws for the same input.
	auto buffer = rtpWithExtension();
	buffer[19] = 0x40;
	auto *header = as<RtpHeader>(buffer);
	CHECK_GT(offsetIn(buffer, header->getBody(buffer.size())), ptrdiff_t(buffer.size()));
	CHECK_THROWS_AS(header->getBodySize(buffer.size()), std::out_of_range);
}

TEST(RtpHeader, getBodySize) {
	auto buffer = rtpWithExtension();
	CHECK_EQ(as<RtpHeader>(buffer)->getBodySize(buffer.size()), size_t(3));
	CHECK_EQ(as<RtpHeader>(buffer)->getBodySize(24), size_t(0));
	CHECK_THROWS_AS(as<RtpHeader>(buffer)->getBodySize(23), std::out_of_range);

	auto plain = rtpWithCsrcs();
	plain[0] = 0x82;
	CHECK_EQ(as<RtpHeader>(plain)->getBodySize(plain.size()), size_t(0));
	CHECK_EQ(as<RtpHeader>(plain)->getBodySize(plain.size() + 0), size_t(0));
}

TEST(RtpHeader, getBodySize_paddingIgnored) {
	// The padding bit is not taken into account: padding bytes are counted as body.
	auto buffer = rtpWithExtension();
	buffer[0] |= 0x20;
	buffer.back() = 0x01;
	CHECK(as<RtpHeader>(buffer)->padding());
	CHECK_EQ(as<RtpHeader>(buffer)->getBodySize(buffer.size()), size_t(3));
}

TEST(RtpHeader, getExtensionHeaderSize_deprecated) {
	auto buffer = rtpWithExtension();
	CHECK_EQ(as<RtpHeader>(buffer)->getExtensionHeaderSize(), size_t(8));
	buffer[0] = 0x81;
	CHECK_EQ(as<RtpHeader>(buffer)->getExtensionHeaderSize(), size_t(0));
}

TEST(RtpHeader, getExtensionHeader_deprecated) {
	auto buffer = rtpWithExtension();
	CHECK_EQ(offsetIn(buffer, as<RtpHeader>(buffer)->getExtensionHeader()), ptrdiff_t(16));
	CHECK_EQ(offsetIn(buffer, asConst<RtpHeader>(buffer)->getExtensionHeader()), ptrdiff_t(16));
	buffer[0] = 0x81;
	CHECK(as<RtpHeader>(buffer)->getExtensionHeader() == nullptr);
	CHECK(asConst<RtpHeader>(buffer)->getExtensionHeader() == nullptr);
}

TEST(RtpHeader, getBody_deprecated) {
	auto buffer = rtpWithExtension();
	CHECK_EQ(offsetIn(buffer, as<RtpHeader>(buffer)->getBody()), ptrdiff_t(24));
	CHECK_EQ(offsetIn(buffer, asConst<RtpHeader>(buffer)->getBody()), ptrdiff_t(24));
	buffer[0] = 0x81;
	CHECK_EQ(offsetIn(buffer, as<RtpHeader>(buffer)->getBody()), ptrdiff_t(16));
	CHECK_EQ(offsetIn(buffer, asConst<RtpHeader>(buffer)->getBody()), ptrdiff_t(16));
}

TEST(RtpHeader, log) {
	auto buffer = rtpWithCsrcs();
	CHECK_NOTHROW(as<RtpHeader>(buffer)->log());
	buffer[0] = 0x80;
	buffer[1] = 0x00;
	CHECK_NOTHROW(as<RtpHeader>(buffer)->log());
}

TEST(RtpHeader, preparePacket) {
	Bytes buffer(12, 0);
	auto *header = as<RtpHeader>(buffer);
	header->preparePacket();
	CHECK_EQ(int(buffer[0]), 0x80);
	CHECK_EQ(int(header->version()), 2);
	CHECK(!header->padding());
	CHECK(!header->extension());
	CHECK_EQ(int(header->csrcCount()), 0);
}

TEST(RtpHeader, setSeqNumber) {
	Bytes buffer(12, 0);
	as<RtpHeader>(buffer)->setSeqNumber(0xABCD);
	CHECK_EQ(int(buffer[2]), 0xAB);
	CHECK_EQ(int(buffer[3]), 0xCD);
	CHECK_EQ(as<RtpHeader>(buffer)->seqNumber(), uint16_t(0xABCD));
	as<RtpHeader>(buffer)->setSeqNumber(0xFFFF);
	CHECK_EQ(as<RtpHeader>(buffer)->seqNumber(), uint16_t(0xFFFF));
}

TEST(RtpHeader, setPayloadType) {
	Bytes buffer(12, 0);
	buffer[1] = 0x80; // marker
	as<RtpHeader>(buffer)->setPayloadType(111);
	CHECK_EQ(int(buffer[1]), 0x80 | 111);
	// Out-of-range value is masked to 7 bits and the marker is preserved
	as<RtpHeader>(buffer)->setPayloadType(0xFF);
	CHECK_EQ(int(buffer[1]), 0xFF);
	buffer[1] = 0;
	as<RtpHeader>(buffer)->setPayloadType(0x80 | 5);
	CHECK_EQ(int(buffer[1]), 5);
}

TEST(RtpHeader, setSsrc) {
	Bytes buffer(12, 0);
	as<RtpHeader>(buffer)->setSsrc(0xCAFEBABE);
	CHECK_EQ(be32(buffer, 8), uint32_t(0xCAFEBABE));
	CHECK_EQ(as<RtpHeader>(buffer)->ssrc(), uint32_t(0xCAFEBABE));
}

TEST(RtpHeader, setMarker) {
	Bytes buffer(12, 0);
	buffer[1] = 96;
	as<RtpHeader>(buffer)->setMarker(true);
	CHECK_EQ(int(buffer[1]), 0x80 | 96);
	as<RtpHeader>(buffer)->setMarker(false);
	CHECK_EQ(int(buffer[1]), 96);
}

TEST(RtpHeader, setTimestamp) {
	Bytes buffer(12, 0);
	as<RtpHeader>(buffer)->setTimestamp(0x01020304);
	CHECK_EQ(be32(buffer, 4), uint32_t(0x01020304));
	CHECK_EQ(as<RtpHeader>(buffer)->timestamp(), uint32_t(0x01020304));
}

TEST(RtpHeader, setExtension) {
	Bytes buffer(12, 0);
	buffer[0] = 0xA3;
	as<RtpHeader>(buffer)->setExtension(true);
	CHECK_EQ(int(buffer[0]), 0xB3);
	as<RtpHeader>(buffer)->setExtension(false);
	CHECK_EQ(int(buffer[0]), 0xA3);
}

// RtpExtensionHeader

TEST(RtpExtensionHeader, profileSpecificId) {
	Bytes buffer = {0x10, 0x00, 0x00, 0x00};
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->profileSpecificId(), uint16_t(0x1000));
}

TEST(RtpExtensionHeader, headerLength) {
	Bytes buffer = {0xBE, 0xDE, 0x01, 0x02};
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->headerLength(), uint16_t(0x0102));
}

TEST(RtpExtensionHeader, getSize) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x03};
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->getSize(), size_t(12));
	buffer[2] = 0xFF;
	buffer[3] = 0xFF;
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->getSize(), size_t(0xFFFF * 4));
	buffer[2] = buffer[3] = 0;
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->getSize(), size_t(0));
}

TEST(RtpExtensionHeader, getBody) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x01, 0x10, 0x20, 0x30, 0x40};
	CHECK_EQ(offsetIn(buffer, as<RtpExtensionHeader>(buffer)->getBody()), ptrdiff_t(4));
	CHECK_EQ(offsetIn(buffer, asConst<RtpExtensionHeader>(buffer)->getBody()), ptrdiff_t(4));
}

TEST(RtpExtensionHeader, setProfileSpecificId) {
	Bytes buffer(4, 0);
	as<RtpExtensionHeader>(buffer)->setProfileSpecificId(0x1000);
	CHECK_EQ(be16(buffer, 0), uint16_t(0x1000));
}

TEST(RtpExtensionHeader, setHeaderLength) {
	Bytes buffer(4, 0);
	as<RtpExtensionHeader>(buffer)->setHeaderLength(0x0203);
	CHECK_EQ(be16(buffer, 2), uint16_t(0x0203));
	CHECK_EQ(as<RtpExtensionHeader>(buffer)->getSize(), size_t(0x0203 * 4));
}

TEST(RtpExtensionHeader, clearBody) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x02, 1, 2, 3, 4, 5, 6, 7, 8, 0xEE};
	as<RtpExtensionHeader>(buffer)->clearBody();
	CHECK_EQ(buffer, (Bytes{0xBE, 0xDE, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0xEE}));
}

TEST(RtpExtensionHeader, writeOneByteHeader) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 0};
	auto *extension = as<RtpExtensionHeader>(buffer);
	const byte value[] = {byte(0xAA), byte(0xBB)};
	CHECK_EQ(extension->writeOneByteHeader(0, 3, value, 2), size_t(3));
	CHECK_EQ(int(buffer[4]), 0x31); // id 3, length - 1 == 1
	CHECK_EQ(int(buffer[5]), 0xAA);
	CHECK_EQ(int(buffer[6]), 0xBB);
	CHECK_EQ(extension->writeOneByteHeader(3, 14, value, 1), size_t(2));
	CHECK_EQ(int(buffer[7]), 0xE0); // id 14, length - 1 == 0
	CHECK_EQ(int(buffer[8]), 0xAA);
}

TEST(RtpExtensionHeader, writeOneByteHeader_invalid) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x05};
	buffer.resize(4 + 20, 0);
	auto *extension = as<RtpExtensionHeader>(buffer);
	byte value[17] = {};
	CHECK_EQ(extension->writeOneByteHeader(0, 0, value, 1), size_t(0));  // id 0 reserved
	CHECK_EQ(extension->writeOneByteHeader(0, 15, value, 1), size_t(0)); // id 15 reserved
	CHECK_EQ(extension->writeOneByteHeader(0, 1, value, 0), size_t(0));  // empty
	CHECK_EQ(extension->writeOneByteHeader(0, 1, value, 17), size_t(0)); // too long
	CHECK_EQ(extension->writeOneByteHeader(0, 1, value, 16), size_t(17));
	CHECK_EQ(int(buffer[4]), 0x1F);
	// Exactly fits at the end / one byte too long
	CHECK_EQ(extension->writeOneByteHeader(18, 1, value, 1), size_t(2));
	CHECK_EQ(extension->writeOneByteHeader(19, 1, value, 1), size_t(0));
	CHECK_EQ(extension->writeOneByteHeader(std::numeric_limits<size_t>::max() / 2, 1, value, 1),
	         size_t(0));
}

TEST(RtpExtensionHeader, writeTwoByteHeader) {
	Bytes buffer = {0x10, 0x00, 0x00, 0x02, 0, 0, 0, 0, 0, 0, 0, 0};
	auto *extension = as<RtpExtensionHeader>(buffer);
	const byte value[] = {byte(0x01), byte(0x02), byte(0x03)};
	CHECK_EQ(extension->writeTwoByteHeader(0, 200, value, 3), size_t(5));
	CHECK_EQ(buffer, (Bytes{0x10, 0x00, 0x00, 0x02, 200, 3, 1, 2, 3, 0, 0, 0}));
	// Zero-length elements are allowed in the two-byte form
	CHECK_EQ(extension->writeTwoByteHeader(5, 7, value, 0), size_t(2));
	CHECK_EQ(int(buffer[9]), 7);
	CHECK_EQ(int(buffer[10]), 0);
}

TEST(RtpExtensionHeader, writeTwoByteHeader_invalid) {
	Bytes buffer = {0x10, 0x00, 0x00, 0x01, 0, 0, 0, 0};
	auto *extension = as<RtpExtensionHeader>(buffer);
	byte value[256] = {};
	CHECK_EQ(extension->writeTwoByteHeader(0, 0, value, 1), size_t(0));
	CHECK_EQ(extension->writeTwoByteHeader(0, 1, value, 256), size_t(0));
	CHECK_EQ(extension->writeTwoByteHeader(0, 1, value, 3), size_t(0)); // 2 + 3 > 4
	CHECK_EQ(extension->writeTwoByteHeader(0, 1, value, 2), size_t(4));
	CHECK_EQ(extension->writeTwoByteHeader(3, 1, value, 0), size_t(0));
}

TEST(RtpExtensionHeader, writeCurrentVideoOrientation) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x01, 0, 0, 0, 0};
	auto *extension = as<RtpExtensionHeader>(buffer);
	CHECK_EQ(extension->writeCurrentVideoOrientation(false, 0, 4, 0x03), size_t(2));
	CHECK_EQ(int(buffer[4]), 0x40);
	CHECK_EQ(int(buffer[5]), 0x03);
	CHECK_EQ(extension->writeCurrentVideoOrientation(true, 0, 4, 0x01), size_t(3));
	CHECK_EQ(int(buffer[4]), 4);
	CHECK_EQ(int(buffer[5]), 1);
	CHECK_EQ(int(buffer[6]), 0x01);
	CHECK_EQ(extension->writeCurrentVideoOrientation(true, 2, 4, 0x01), size_t(0));
}

TEST(RtpExtensionHeader, writeHeader) {
	Bytes buffer = {0xBE, 0xDE, 0x00, 0x01, 0, 0, 0, 0};
	auto *extension = as<RtpExtensionHeader>(buffer);
	const byte value[] = {byte(0x55)};
	CHECK_EQ(extension->writeHeader(false, 0, 2, value, 1), size_t(2));
	CHECK_EQ(int(buffer[4]), 0x20);
	CHECK_EQ(int(buffer[5]), 0x55);
	CHECK_EQ(extension->writeHeader(true, 2, 2, value, 0), size_t(2));
	CHECK_EQ(int(buffer[6]), 2);
	CHECK_EQ(int(buffer[7]), 0);
}

// RtcpReportBlock

TEST(RtcpReportBlock, getSSRC) {
	Bytes buffer(24, 0);
	buffer[0] = 0x12;
	buffer[3] = 0x78;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->getSSRC(), uint32_t(0x12000078));
}

TEST(RtcpReportBlock, preparePacket) {
	Bytes buffer(24, 0xFF);
	as<RtcpReportBlock>(buffer)->preparePacket(0x11223344, 0x80, 0x123456, 0xABCD, 2, 77,
	                                           0x0000123456789ABCull, 65536);
	CHECK_EQ(buffer,
	         (Bytes{0x11, 0x22, 0x33, 0x44, 0x80, 0x12, 0x34, 0x56, 0x00, 0x02, 0xAB, 0xCD,
	                0x00, 0x00, 0x00, 77,   0x12, 0x34, 0x56, 0x78, 0x00, 0x01, 0x00, 0x00}));
	const auto *block = as<RtcpReportBlock>(buffer);
	CHECK_EQ(block->getSSRC(), uint32_t(0x11223344));
	CHECK_EQ(int(block->getFractionLost()), 0x80);
	CHECK_EQ(block->getPacketsLostCount(), 0x123456u);
	CHECK_EQ(block->highestSeqNo(), uint16_t(0xABCD));
	CHECK_EQ(block->seqNoCycles(), uint16_t(2));
	CHECK_EQ(block->jitter(), uint32_t(77));
	CHECK_EQ(block->getNTPOfSR(), uint64_t(0x123456780000ull));
	CHECK_EQ(block->delaySinceSR(), uint32_t(65536));
}

TEST(RtcpReportBlock, setSSRC) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setSSRC(0xA1B2C3D4);
	CHECK_EQ(be32(buffer, 0), uint32_t(0xA1B2C3D4));
}

TEST(RtcpReportBlock, setPacketsLost) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setPacketsLost(0xFF, 0x00FFFFFF);
	CHECK_EQ(be32(buffer, 4), uint32_t(0xFFFFFFFF));
	// Packets lost is masked to 24 bits and must not leak into the fraction
	as<RtcpReportBlock>(buffer)->setPacketsLost(0x01, 0xFF000002);
	CHECK_EQ(be32(buffer, 4), uint32_t(0x01000002));
}

TEST(RtcpReportBlock, getFractionLost) {
	Bytes buffer(24, 0);
	buffer[4] = 0x40;
	buffer[5] = 0xFF;
	CHECK_EQ(int(as<RtcpReportBlock>(buffer)->getFractionLost()), 0x40);
}

TEST(RtcpReportBlock, getPacketsLostCount) {
	Bytes buffer(24, 0);
	buffer[4] = 0xFF;
	buffer[5] = 0x01;
	buffer[6] = 0x02;
	buffer[7] = 0x03;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->getPacketsLostCount(), 0x010203u);
}

TEST(RtcpReportBlock, seqNoCycles) {
	Bytes buffer(24, 0);
	buffer[8] = 0x12;
	buffer[9] = 0x34;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->seqNoCycles(), uint16_t(0x1234));
}

TEST(RtcpReportBlock, highestSeqNo) {
	Bytes buffer(24, 0);
	buffer[10] = 0x56;
	buffer[11] = 0x78;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->highestSeqNo(), uint16_t(0x5678));
}

TEST(RtcpReportBlock, extendedHighestSeqNo) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setSeqNo(0x5678, 0x1234);
	CHECK_EQ(as<RtcpReportBlock>(buffer)->extendedHighestSeqNo(), uint32_t(0x12345678));
	as<RtcpReportBlock>(buffer)->setSeqNo(0xFFFF, 0xFFFF);
	CHECK_EQ(as<RtcpReportBlock>(buffer)->extendedHighestSeqNo(), uint32_t(0xFFFFFFFF));
}

TEST(RtcpReportBlock, jitter) {
	Bytes buffer(24, 0);
	buffer[12] = 0x01;
	buffer[15] = 0x02;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->jitter(), uint32_t(0x01000002));
}

TEST(RtcpReportBlock, delaySinceSR) {
	Bytes buffer(24, 0);
	buffer[20] = 0x80;
	buffer[23] = 0x01;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->delaySinceSR(), uint32_t(0x80000001));
}

TEST(RtcpReportBlock, setSeqNo) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setSeqNo(0xAABB, 0xCCDD);
	CHECK_EQ(be16(buffer, 8), uint16_t(0xCCDD));
	CHECK_EQ(be16(buffer, 10), uint16_t(0xAABB));
}

TEST(RtcpReportBlock, setJitter) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setJitter(0xDEADBEEF);
	CHECK_EQ(be32(buffer, 12), uint32_t(0xDEADBEEF));
}

TEST(RtcpReportBlock, setNTPOfSR) {
	Bytes buffer(24, 0);
	// Only the middle 32 bits of the 64-bit NTP timestamp are kept
	as<RtcpReportBlock>(buffer)->setNTPOfSR(0xAABBCCDDEEFF1122ull);
	CHECK_EQ(be32(buffer, 16), uint32_t(0xCCDDEEFF));
}

TEST(RtcpReportBlock, getNTPOfSR) {
	Bytes buffer(24, 0);
	buffer[16] = 0xCC;
	buffer[17] = 0xDD;
	buffer[18] = 0xEE;
	buffer[19] = 0xFF;
	CHECK_EQ(as<RtcpReportBlock>(buffer)->getNTPOfSR(), uint64_t(0xCCDDEEFF0000ull));
}

TEST(RtcpReportBlock, setDelaySinceSR) {
	Bytes buffer(24, 0);
	as<RtcpReportBlock>(buffer)->setDelaySinceSR(0x00010002);
	CHECK_EQ(be32(buffer, 20), uint32_t(0x00010002));
}

TEST(RtcpReportBlock, log) {
	Bytes buffer(24, 0x5A);
	CHECK_NOTHROW(as<RtcpReportBlock>(buffer)->log());
}

// RtcpHeader

TEST(RtcpHeader, version) {
	Bytes buffer = {0x81, 0xC9, 0x00, 0x07};
	CHECK_EQ(int(as<RtcpHeader>(buffer)->version()), 2);
	buffer[0] = 0x01;
	CHECK_EQ(int(as<RtcpHeader>(buffer)->version()), 0);
}

TEST(RtcpHeader, padding) {
	Bytes buffer = {0xA1, 0xC9, 0x00, 0x07};
	CHECK(as<RtcpHeader>(buffer)->padding());
	buffer[0] = 0x81;
	CHECK(!as<RtcpHeader>(buffer)->padding());
}

TEST(RtcpHeader, reportCount) {
	Bytes buffer = {0x9F, 0xC9, 0x00, 0x07};
	CHECK_EQ(int(as<RtcpHeader>(buffer)->reportCount()), 31);
	buffer[0] = 0xA0;
	CHECK_EQ(int(as<RtcpHeader>(buffer)->reportCount()), 0);
}

TEST(RtcpHeader, payloadType) {
	Bytes buffer = {0x81, 0xC9, 0x00, 0x07};
	CHECK_EQ(int(as<RtcpHeader>(buffer)->payloadType()), 201);
}

TEST(RtcpHeader, length) {
	Bytes buffer = {0x81, 0xC9, 0x01, 0x02};
	CHECK_EQ(as<RtcpHeader>(buffer)->length(), uint16_t(0x0102));
}

TEST(RtcpHeader, lengthInBytes) {
	Bytes buffer = {0x81, 0xC9, 0x00, 0x07};
	CHECK_EQ(as<RtcpHeader>(buffer)->lengthInBytes(), size_t(32));
	buffer[3] = 0;
	CHECK_EQ(as<RtcpHeader>(buffer)->lengthInBytes(), size_t(4));
	buffer[2] = buffer[3] = 0xFF;
	CHECK_EQ(as<RtcpHeader>(buffer)->lengthInBytes(), size_t(262144));
}

TEST(RtcpHeader, setPayloadType) {
	Bytes buffer(4, 0);
	as<RtcpHeader>(buffer)->setPayloadType(206);
	CHECK_EQ(int(buffer[1]), 206);
}

TEST(RtcpHeader, setReportCount) {
	Bytes buffer = {0xA0, 0, 0, 0};
	as<RtcpHeader>(buffer)->setReportCount(5);
	CHECK_EQ(int(buffer[0]), 0xA5);
	as<RtcpHeader>(buffer)->setReportCount(0xFF);
	CHECK_EQ(int(buffer[0]), 0xBF);
}

TEST(RtcpHeader, setLength) {
	Bytes buffer(4, 0);
	as<RtcpHeader>(buffer)->setLength(0x1234);
	CHECK_EQ(be16(buffer, 2), uint16_t(0x1234));
}

TEST(RtcpHeader, prepareHeader) {
	Bytes buffer(4, 0xFF);
	as<RtcpHeader>(buffer)->prepareHeader(201, 1, 7);
	CHECK_EQ(buffer, (Bytes{0x81, 0xC9, 0x00, 0x07}));
	as<RtcpHeader>(buffer)->prepareHeader(200, 33, 0);
	CHECK_EQ(buffer, (Bytes{0x81, 0xC8, 0x00, 0x00}));
}

TEST(RtcpHeader, log) {
	Bytes buffer = {0x81, 0xC9, 0x00, 0x07};
	CHECK_NOTHROW(as<RtcpHeader>(buffer)->log());
}

// RtcpFbHeader

TEST(RtcpFbHeader, packetSenderSSRC) {
	Bytes buffer = {0x81, 0xCE, 0x00, 0x02, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
	CHECK_EQ(as<RtcpFbHeader>(buffer)->packetSenderSSRC(), uint32_t(0x01020304));
}

TEST(RtcpFbHeader, mediaSourceSSRC) {
	Bytes buffer = {0x81, 0xCE, 0x00, 0x02, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
	CHECK_EQ(as<RtcpFbHeader>(buffer)->mediaSourceSSRC(), uint32_t(0x05060708));
}

TEST(RtcpFbHeader, setPacketSenderSSRC) {
	Bytes buffer(12, 0);
	as<RtcpFbHeader>(buffer)->setPacketSenderSSRC(0xAABBCCDD);
	CHECK_EQ(be32(buffer, 4), uint32_t(0xAABBCCDD));
	CHECK_EQ(be32(buffer, 8), uint32_t(0));
}

TEST(RtcpFbHeader, setMediaSourceSSRC) {
	Bytes buffer(12, 0);
	as<RtcpFbHeader>(buffer)->setMediaSourceSSRC(0xAABBCCDD);
	CHECK_EQ(be32(buffer, 4), uint32_t(0));
	CHECK_EQ(be32(buffer, 8), uint32_t(0xAABBCCDD));
}

TEST(RtcpFbHeader, log) {
	Bytes buffer = {0x81, 0xCE, 0x00, 0x02, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
	CHECK_NOTHROW(as<RtcpFbHeader>(buffer)->log());
}

// RtcpSr

TEST(RtcpSr, Size) {
	CHECK_EQ(RtcpSr::Size(0), 28u);
	CHECK_EQ(RtcpSr::Size(1), 52u);
	CHECK_EQ(RtcpSr::Size(31), 28u + 31u * 24u);
	CHECK_EQ(size_t(RtcpSr::Size(1)), sizeof(RtcpSr));
}

TEST(RtcpSr, preparePacket) {
	Bytes buffer(RtcpSr::Size(2), 0);
	auto *sr = as<RtcpSr>(buffer);
	sr->preparePacket(0x01020304, 2);
	CHECK_EQ(int(buffer[0]), 0x82);
	CHECK_EQ(int(buffer[1]), 200);
	CHECK_EQ(be16(buffer, 2), uint16_t(18));
	CHECK_EQ(be32(buffer, 4), uint32_t(0x01020304));
	CHECK_EQ(sr->getSize(), buffer.size());
}

TEST(RtcpSr, getReportBlock) {
	Bytes buffer(RtcpSr::Size(2), 0);
	auto *sr = as<RtcpSr>(buffer);
	sr->preparePacket(1, 2);
	CHECK_EQ(offsetIn(buffer, sr->getReportBlock(0)), ptrdiff_t(28));
	CHECK_EQ(offsetIn(buffer, sr->getReportBlock(1)), ptrdiff_t(52));
	CHECK(sr->getReportBlock(2) == nullptr);
	CHECK(sr->getReportBlock(-1) == nullptr);

	const auto *constSr = asConst<RtcpSr>(buffer);
	CHECK_EQ(offsetIn(buffer, constSr->getReportBlock(1)), ptrdiff_t(52));
	CHECK(constSr->getReportBlock(2) == nullptr);
	CHECK(constSr->getReportBlock(-1) == nullptr);
}

TEST(RtcpSr, getReportBlock_lengthTooShort) {
	// length < 6 makes (lengthInBytes() - 24) wrap around; the result still ends up rejecting
	// every index, because the truncated int is negative.
	Bytes buffer(RtcpSr::Size(1), 0);
	auto *sr = as<RtcpSr>(buffer);
	for (uint16_t length = 0; length <= 6; ++length) {
		sr->header.prepareHeader(200, 1, length);
		CHECK(sr->getReportBlock(0) == nullptr);
		CHECK(asConst<RtcpSr>(buffer)->getReportBlock(0) == nullptr);
	}
}

#if 0 // BUG: RtcpSr::getReportBlock subtracts 24 instead of 28: returns a block extending 4 bytes
      // past the packet
TEST(RtcpSr, getReportBlock_blockPastLength) {
	// length 11 -> 48 bytes: 28-byte sender info + only 20 bytes, not a full 24-byte block
	Bytes buffer = {0x81, 0xC8, 0x00, 0x0B};
	buffer.resize(48, 0);
	const auto *sr = asConst<RtcpSr>(buffer);
	const auto *block = sr->getReportBlock(0);
	CHECK(block == nullptr);
	if (block)
		(void)block->delaySinceSR(); // heap-buffer-overflow: reads bytes 48..51
}
#endif

TEST(RtcpSr, getReportBlock_ignoresReportCount) {
	// Bounds come from the length field only, not from the report count
	Bytes buffer(RtcpSr::Size(1), 0);
	auto *sr = as<RtcpSr>(buffer);
	sr->header.prepareHeader(200, 0, 12);
	CHECK(sr->getReportBlock(0) != nullptr);
}

TEST(RtcpSr, getSize) {
	Bytes buffer = {0x80, 0xC8, 0x00, 0x06};
	buffer.resize(28, 0);
	CHECK_EQ(as<RtcpSr>(buffer)->getSize(), size_t(28));
	buffer[2] = buffer[3] = 0xFF;
	CHECK_EQ(as<RtcpSr>(buffer)->getSize(), size_t(262144));
}

TEST(RtcpSr, ntpTimestamp) {
	Bytes buffer(RtcpSr::Size(0), 0);
	for (int i = 0; i < 8; ++i)
		buffer[8 + i] = uint8_t(i + 1);
	CHECK_EQ(as<RtcpSr>(buffer)->ntpTimestamp(), uint64_t(0x0102030405060708ull));
}

TEST(RtcpSr, rtpTimestamp) {
	Bytes buffer(RtcpSr::Size(0), 0);
	buffer[16] = 0x0A;
	buffer[19] = 0x0B;
	CHECK_EQ(as<RtcpSr>(buffer)->rtpTimestamp(), uint32_t(0x0A00000B));
}

TEST(RtcpSr, packetCount) {
	Bytes buffer(RtcpSr::Size(0), 0);
	buffer[20] = 0x01;
	buffer[23] = 0x02;
	CHECK_EQ(as<RtcpSr>(buffer)->packetCount(), uint32_t(0x01000002));
}

TEST(RtcpSr, octetCount) {
	Bytes buffer(RtcpSr::Size(0), 0);
	buffer[24] = 0x03;
	buffer[27] = 0x04;
	CHECK_EQ(as<RtcpSr>(buffer)->octetCount(), uint32_t(0x03000004));
}

TEST(RtcpSr, senderSSRC) {
	Bytes buffer(RtcpSr::Size(0), 0);
	buffer[4] = 0xFE;
	buffer[7] = 0x01;
	CHECK_EQ(as<RtcpSr>(buffer)->senderSSRC(), uint32_t(0xFE000001));
}

TEST(RtcpSr, setNtpTimestamp) {
	Bytes buffer(RtcpSr::Size(0), 0);
	as<RtcpSr>(buffer)->setNtpTimestamp(0x0102030405060708ull);
	for (int i = 0; i < 8; ++i)
		CHECK_EQ(int(buffer[8 + i]), i + 1);
}

TEST(RtcpSr, setRtpTimestamp) {
	Bytes buffer(RtcpSr::Size(0), 0);
	as<RtcpSr>(buffer)->setRtpTimestamp(0x11223344);
	CHECK_EQ(be32(buffer, 16), uint32_t(0x11223344));
}

TEST(RtcpSr, setOctetCount) {
	Bytes buffer(RtcpSr::Size(0), 0);
	as<RtcpSr>(buffer)->setOctetCount(0x55667788);
	CHECK_EQ(be32(buffer, 24), uint32_t(0x55667788));
	CHECK_EQ(be32(buffer, 20), uint32_t(0));
}

TEST(RtcpSr, setPacketCount) {
	Bytes buffer(RtcpSr::Size(0), 0);
	as<RtcpSr>(buffer)->setPacketCount(0x99AABBCC);
	CHECK_EQ(be32(buffer, 20), uint32_t(0x99AABBCC));
	CHECK_EQ(be32(buffer, 24), uint32_t(0));
}

TEST(RtcpSr, log) {
	Bytes buffer(RtcpSr::Size(2), 0);
	auto *sr = as<RtcpSr>(buffer);
	sr->preparePacket(1, 2);
	CHECK_NOTHROW(sr->log());
	// Report count larger than what the length allows: extra blocks are skipped
	sr->header.setReportCount(31);
	CHECK_NOTHROW(sr->log());
}

// RtcpSdesItem

TEST(RtcpSdesItem, Size) {
	CHECK_EQ(RtcpSdesItem::Size(0), 2u);
	CHECK_EQ(RtcpSdesItem::Size(3), 5u);
	CHECK_EQ(RtcpSdesItem::Size(255), 257u);
}

TEST(RtcpSdesItem, text) {
	Bytes buffer = {1, 3, 'a', 'b', 'c'};
	CHECK_EQ(as<RtcpSdesItem>(buffer)->text(), string("abc"));
	buffer[1] = 0;
	CHECK_EQ(as<RtcpSdesItem>(buffer)->text(), string());
}

TEST(RtcpSdesItem, setText) {
	Bytes buffer(2 + 5, 0);
	buffer[0] = 1;
	auto *item = as<RtcpSdesItem>(buffer);
	item->setText("hello");
	CHECK_EQ(buffer, (Bytes{1, 5, 'h', 'e', 'l', 'l', 'o'}));
	CHECK_EQ(item->text(), string("hello"));
	item->setText("");
	CHECK_EQ(int(item->length()), 0);
}

TEST(RtcpSdesItem, setText_tooLong) {
	Bytes buffer(2 + 256, 0);
	auto *item = as<RtcpSdesItem>(buffer);
	CHECK_THROWS_AS(item->setText(string(256, 'x')), std::invalid_argument);
	CHECK_EQ(int(item->length()), 0);
	CHECK_NOTHROW(item->setText(string(255, 'x')));
	CHECK_EQ(int(item->length()), 255);
}

TEST(RtcpSdesItem, length) {
	Bytes buffer = {1, 7};
	CHECK_EQ(int(as<RtcpSdesItem>(buffer)->length()), 7);
}

// RtcpSdesChunk

TEST(RtcpSdesChunk, Size) {
	CHECK_EQ(RtcpSdesChunk::Size({}), 8u);
	CHECK_EQ(RtcpSdesChunk::Size({1}), 8u);  // 4 + 3 + 1 null
	CHECK_EQ(RtcpSdesChunk::Size({2}), 12u); // 4 + 4 + 1 null -> padded
	CHECK_EQ(RtcpSdesChunk::Size({3}), 12u);
	CHECK_EQ(RtcpSdesChunk::Size({3, 4}), 16u); // 4 + 5 + 6 + 1 = 16
	CHECK_EQ(RtcpSdesChunk::Size({255}), 264u);
}

#if 0 // BUG: RtcpSdesChunk::Size truncates the word count to uint8_t for items > 1019 bytes
TEST(RtcpSdesChunk, Size_largeChunkWordCountTruncated) {
	// 4 items of 255 bytes: 4 * 257 + 1 = 1029 bytes -> 258 words, + 1 word SSRC = 1036 bytes
	// Currently returns 12, because uint8_t(258) == 2
	CHECK_EQ(RtcpSdesChunk::Size({255, 255, 255, 255}), 1036u);
}
#endif

TEST(RtcpSdesChunk, ssrc) {
	Bytes buffer = {0x01, 0x02, 0x03, 0x04, 0, 0, 0, 0};
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->ssrc(), uint32_t(0x01020304));
}

TEST(RtcpSdesChunk, setSSRC) {
	Bytes buffer(8, 0);
	as<RtcpSdesChunk>(buffer)->setSSRC(0xA0B0C0D0);
	CHECK_EQ(be32(buffer, 0), uint32_t(0xA0B0C0D0));
}

TEST(RtcpSdesChunk, getItem) {
	Bytes buffer = {0, 0, 0, 1, 1, 3, 'a', 'b', 'c', 2, 4, 'n', 'a', 'm', 'e', 0};
	auto *chunk = as<RtcpSdesChunk>(buffer);
	CHECK_EQ(offsetIn(buffer, chunk->getItem(0)), ptrdiff_t(4));
	CHECK_EQ(offsetIn(buffer, chunk->getItem(1)), ptrdiff_t(9));
	CHECK_EQ(offsetIn(buffer, chunk->getItem(2)), ptrdiff_t(15));
	CHECK_EQ(chunk->getItem(1)->text(), string("name"));
	CHECK_EQ(int(chunk->getItem(2)->type), 0);

	const auto *constChunk = asConst<RtcpSdesChunk>(buffer);
	CHECK_EQ(offsetIn(buffer, constChunk->getItem(1)), ptrdiff_t(9));
	CHECK_EQ(constChunk->getItem(0)->text(), string("abc"));
}

TEST(RtcpSdesChunk, getSize) {
	Bytes buffer = {0, 0, 0, 1, 1, 3, 'a', 'b', 'c', 2, 4, 'n', 'a', 'm', 'e', 0};
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->getSize(), 16u);
	Bytes empty = {0, 0, 0, 1, 0, 0, 0, 0};
	CHECK_EQ(as<RtcpSdesChunk>(empty)->getSize(), 8u);
}

TEST(RtcpSdesChunk, safelyCountChunkSize) {
	Bytes buffer = {0, 0, 0, 1, 1, 3, 'a', 'b', 'c', 0, 0, 0};
	const auto *chunk = as<RtcpSdesChunk>(buffer);
	CHECK_EQ(chunk->safelyCountChunkSize(12), 12l);
	CHECK_EQ(chunk->safelyCountChunkSize(100), 12l);
	Bytes empty = {0, 0, 0, 1, 0, 0, 0, 0};
	CHECK_EQ(as<RtcpSdesChunk>(empty)->safelyCountChunkSize(8), 8l);
}

TEST(RtcpSdesChunk, safelyCountChunkSize_truncated) {
	Bytes buffer = {0, 0, 0, 1, 1, 3, 'a', 'b', 'c', 0, 0, 0};
	const auto *chunk = as<RtcpSdesChunk>(buffer);
	CHECK_EQ(chunk->safelyCountChunkSize(0), -1l);
	CHECK_EQ(chunk->safelyCountChunkSize(7), -1l);
	// The item fills the chunk completely: no room left for the null terminator
	CHECK_EQ(chunk->safelyCountChunkSize(9), -1l);
	// Item fits with a terminator, but the padded size exceeds the limit
	CHECK_EQ(chunk->safelyCountChunkSize(10), -1l);
	CHECK_EQ(chunk->safelyCountChunkSize(11), -1l);
}

TEST(RtcpSdesChunk, safelyCountChunkSize_itemHeaderTruncated) {
	// Second item starts at the last byte: its length byte is out of bounds
	Bytes buffer = {0, 0, 0, 1, 1, 1, 'x', 1};
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->safelyCountChunkSize(8), -1l);
}

TEST(RtcpSdesChunk, safelyCountChunkSize_itemLengthPastEnd) {
	Bytes buffer = {0, 0, 0, 1, 1, 0xFF, 'x', 'y'};
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->safelyCountChunkSize(8), -1l);
}

TEST(RtcpSdesChunk, safelyCountChunkSize_manyEmptyItems) {
	// 4 + 2 * 10 + 1 null = 25 -> 28 bytes
	Bytes buffer(28, 0);
	for (int i = 0; i < 10; ++i)
		buffer[4 + 2 * i] = 1;
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->safelyCountChunkSize(28), 28l);
	CHECK_EQ(as<RtcpSdesChunk>(buffer)->safelyCountChunkSize(27), -1l);
}

// RtcpSdes

namespace {

// SDES with two chunks: {ssrc 1, CNAME "abc"} and {ssrc 2, no items}
Bytes sdesTwoChunks() {
	return {0x82, 0xCA, 0x00, 0x05, 0, 0, 0, 1, 1, 3, 'a', 'b',
	        'c',  0,    0,    0,    0, 0, 0, 2, 0, 0, 0,   0};
}

} // namespace

TEST(RtcpSdes, Size) {
	CHECK_EQ(RtcpSdes::Size({}), 4u);
	CHECK_EQ(RtcpSdes::Size({{3}}), 16u);
	CHECK_EQ(RtcpSdes::Size({{3}, {}}), 24u);
}

TEST(RtcpSdes, isValid) {
	auto buffer = sdesTwoChunks();
	CHECK(as<RtcpSdes>(buffer)->isValid());
	Bytes empty = {0x80, 0xCA, 0x00, 0x00};
	CHECK(as<RtcpSdes>(empty)->isValid());
}

TEST(RtcpSdes, isValid_truncatedChunk) {
	auto buffer = sdesTwoChunks();
	buffer[3] = 1; // chunks size 4 < 8
	CHECK(!as<RtcpSdes>(buffer)->isValid());
	buffer[3] = 4; // second chunk would be only 4 bytes
	CHECK(!as<RtcpSdes>(buffer)->isValid());
}

TEST(RtcpSdes, isValid_itemLengthLies) {
	auto buffer = sdesTwoChunks();
	buffer[9] = 200; // CNAME length way past the packet
	CHECK(!as<RtcpSdes>(buffer)->isValid());
	CHECK_EQ(as<RtcpSdes>(buffer)->chunksCount(), 0u);
}

TEST(RtcpSdes, isValid_sizeMismatch) {
	// Padding of the last chunk is missing: chunk needs 8 bytes but only 4 remain
	Bytes buffer = {0x81, 0xCA, 0x00, 0x03, 0, 0, 0, 1, 1, 2, 'a', 'b', 0, 0, 0, 0};
	CHECK(as<RtcpSdes>(buffer)->isValid());
	buffer[9] = 7; // item would end exactly at the end of the chunks: no room for the terminator
	CHECK(!as<RtcpSdes>(buffer)->isValid());
}

TEST(RtcpSdes, chunksCount) {
	auto buffer = sdesTwoChunks();
	CHECK_EQ(as<RtcpSdes>(buffer)->chunksCount(), 2u);
	Bytes empty = {0x80, 0xCA, 0x00, 0x00};
	CHECK_EQ(as<RtcpSdes>(empty)->chunksCount(), 0u);
}

TEST(RtcpSdes, getChunk) {
	auto buffer = sdesTwoChunks();
	auto *sdes = as<RtcpSdes>(buffer);
	CHECK_EQ(offsetIn(buffer, sdes->getChunk(0)), ptrdiff_t(4));
	CHECK_EQ(offsetIn(buffer, sdes->getChunk(1)), ptrdiff_t(16));
	CHECK_EQ(sdes->getChunk(1)->ssrc(), uint32_t(2));
	const auto *constSdes = asConst<RtcpSdes>(buffer);
	CHECK_EQ(offsetIn(buffer, constSdes->getChunk(1)), ptrdiff_t(16));
	CHECK_EQ(constSdes->getChunk(0)->getItem(0)->text(), string("abc"));
}

TEST(RtcpSdes, preparePacket) {
	auto buffer = sdesTwoChunks();
	buffer[0] = buffer[1] = buffer[2] = buffer[3] = 0;
	as<RtcpSdes>(buffer)->preparePacket(2);
	CHECK_EQ(int(buffer[0]), 0x82);
	CHECK_EQ(int(buffer[1]), 202);
	CHECK_EQ(be16(buffer, 2), uint16_t(5));
	CHECK(as<RtcpSdes>(buffer)->isValid());
}

TEST(RtcpSdes, isValid_manyChunksIsQuadratic) {
	// getChunk(i) walks all previous chunks, so isValid() and chunksCount() are O(n^2) in the
	// number of chunks. Keep n moderate here; see report for the large-n behaviour.
	const size_t count = 200;
	Bytes buffer(4 + 8 * count, 0);
	as<RtcpSdes>(buffer)->header.prepareHeader(202, 31, uint16_t(2 * count));
	for (size_t i = 0; i < count; ++i)
		buffer[4 + 8 * i + 3] = uint8_t(i);
	CHECK(as<RtcpSdes>(buffer)->isValid());
	CHECK_EQ(as<RtcpSdes>(buffer)->chunksCount(), unsigned(count));
	CHECK_EQ(as<RtcpSdes>(buffer)->getChunk(int(count - 1))->ssrc(), uint32_t(uint8_t(count - 1)));
}

#if 0 // BUG: RtcpSdes isValid()/chunksCount() are O(n^2); dispatchMedia calls chunksCount() per
      // chunk -> O(n^3) DoS
TEST(RtcpSdes, chunksCount_maxSizedPacketIsFast) {
	// ~64 KB SDES packet made of 8-byte empty chunks (fits in one UDP datagram)
	const size_t count = 8000;
	Bytes buffer(4 + 8 * count, 0);
	as<RtcpSdes>(buffer)->header.prepareHeader(202, 31, uint16_t(2 * count));
	auto start = std::chrono::steady_clock::now();
	auto *sdes = as<RtcpSdes>(buffer);
	CHECK(sdes->isValid());
	for (unsigned int i = 0; i < sdes->chunksCount(); i++) // as in PeerConnection::dispatchMedia
		(void)sdes->getChunk(i)->ssrc();
	CHECK_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
}
#endif

// RtcpRr

TEST(RtcpRr, getReportBlock) {
	Bytes buffer(RtcpRr::SizeWithReportBlocks(2), 0);
	auto *rr = as<RtcpRr>(buffer);
	rr->preparePacket(1, 2);
	CHECK_EQ(offsetIn(buffer, rr->getReportBlock(0)), ptrdiff_t(8));
	CHECK_EQ(offsetIn(buffer, rr->getReportBlock(1)), ptrdiff_t(32));
	CHECK(rr->getReportBlock(2) == nullptr);
	CHECK(rr->getReportBlock(-1) == nullptr);
	const auto *constRr = asConst<RtcpRr>(buffer);
	CHECK_EQ(offsetIn(buffer, constRr->getReportBlock(1)), ptrdiff_t(32));
	CHECK(constRr->getReportBlock(2) == nullptr);
	CHECK(constRr->getReportBlock(-1) == nullptr);
}

TEST(RtcpRr, getReportBlock_lengthTooShort) {
	Bytes buffer(RtcpRr::SizeWithReportBlocks(1), 0);
	auto *rr = as<RtcpRr>(buffer);
	for (uint16_t length = 0; length < 6; ++length) {
		rr->header.prepareHeader(201, 1, length);
		CHECK(rr->getReportBlock(0) == nullptr);
	}
	rr->header.prepareHeader(201, 1, 7);
	CHECK(rr->getReportBlock(0) != nullptr);
}

#if 0 // BUG: RtcpRr::getReportBlock subtracts 4 instead of 8: returns a block extending 4 bytes
      // past the packet
TEST(RtcpRr, getReportBlock_blockPastLength) {
	// length 6 -> 28 bytes: header + sender SSRC + only 20 bytes, not a full 24-byte block
	Bytes buffer = {0x81, 0xC9, 0x00, 0x06};
	buffer.resize(28, 0);
	const auto *rr = asConst<RtcpRr>(buffer);
	const auto *block = rr->getReportBlock(0);
	CHECK(block == nullptr);
	if (block)
		(void)block->delaySinceSR(); // heap-buffer-overflow: reads bytes 28..31
}
#endif

TEST(RtcpRr, SizeWithReportBlocks) {
	CHECK_EQ(RtcpRr::SizeWithReportBlocks(0), size_t(8));
	CHECK_EQ(RtcpRr::SizeWithReportBlocks(1), sizeof(RtcpRr));
	CHECK_EQ(RtcpRr::SizeWithReportBlocks(255), size_t(8 + 255 * 24));
}

TEST(RtcpRr, senderSSRC) {
	Bytes buffer = {0x80, 0xC9, 0x00, 0x01, 0x12, 0x34, 0x56, 0x78};
	CHECK_EQ(as<RtcpRr>(buffer)->senderSSRC(), uint32_t(0x12345678));
}

TEST(RtcpRr, isSenderReport) {
	Bytes buffer = {0x80, 0xC8, 0x00, 0x01, 0, 0, 0, 0};
	CHECK(as<RtcpRr>(buffer)->isSenderReport());
	buffer[1] = 201;
	CHECK(!as<RtcpRr>(buffer)->isSenderReport());
}

TEST(RtcpRr, isReceiverReport) {
	Bytes buffer = {0x80, 0xC9, 0x00, 0x01, 0, 0, 0, 0};
	CHECK(as<RtcpRr>(buffer)->isReceiverReport());
	buffer[1] = 200;
	CHECK(!as<RtcpRr>(buffer)->isReceiverReport());
}

TEST(RtcpRr, getSize) {
	Bytes buffer = {0x80, 0xC9, 0x00, 0x07, 0, 0, 0, 0};
	CHECK_EQ(as<RtcpRr>(buffer)->getSize(), size_t(32));
}

TEST(RtcpRr, preparePacket) {
	Bytes buffer(RtcpRr::SizeWithReportBlocks(1), 0xFF);
	as<RtcpRr>(buffer)->preparePacket(0xAABBCCDD, 1);
	CHECK_EQ(int(buffer[0]), 0x81);
	CHECK_EQ(int(buffer[1]), 201);
	CHECK_EQ(be16(buffer, 2), uint16_t(7));
	CHECK_EQ(be32(buffer, 4), uint32_t(0xAABBCCDD));
	CHECK_EQ(as<RtcpRr>(buffer)->getSize(), buffer.size());
}

TEST(RtcpRr, setSenderSSRC) {
	Bytes buffer(8, 0);
	as<RtcpRr>(buffer)->setSenderSSRC(0x01020304);
	CHECK_EQ(be32(buffer, 4), uint32_t(0x01020304));
}

TEST(RtcpRr, log) {
	Bytes buffer(RtcpRr::SizeWithReportBlocks(1), 0);
	auto *rr = as<RtcpRr>(buffer);
	rr->preparePacket(1, 1);
	CHECK_NOTHROW(rr->log());
	rr->header.setReportCount(31);
	CHECK_NOTHROW(rr->log());
}

// RtcpRemb

TEST(RtcpRemb, SizeWithSSRCs) {
	CHECK_EQ(RtcpRemb::SizeWithSSRCs(1), sizeof(RtcpRemb));
	CHECK_EQ(RtcpRemb::SizeWithSSRCs(1), size_t(24));
	CHECK_EQ(RtcpRemb::SizeWithSSRCs(3), size_t(32));
	CHECK_EQ(RtcpRemb::SizeWithSSRCs(0), size_t(20));
}

TEST(RtcpRemb, getSize) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(2), 0);
	as<RtcpRemb>(buffer)->preparePacket(1, 2, 1000);
	CHECK_EQ(as<RtcpRemb>(buffer)->getSize(), 28u);
}

TEST(RtcpRemb, preparePacket) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(2), 0xFF);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(0x01020304, 2, 1000000);
	// 1000000 = 250000 * 2^2
	CHECK_EQ(buffer, (Bytes{0x8F, 0xCE, 0x00, 0x06, 0x01, 0x02, 0x03, 0x04, 0x00, 0x00,
	                        0x00, 0x00, 'R',  'E',  'M',  'B',  0x02, 0x0B, 0xD0, 0x90,
	                        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}));
	CHECK(remb->hasValidId());
	CHECK_EQ(remb->getBitrate(), 1000000u);
	CHECK_EQ(remb->getSSRCCount(), 2);
}

TEST(RtcpRemb, setBitrate) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->setBitrate(1, 0x3FFFF);
	CHECK_EQ(be32(buffer, 16), uint32_t(0x0103FFFF));
	CHECK_EQ(be16(buffer, 2), uint16_t(5));
	// 0x40000 = 0x20000 * 2^1
	remb->setBitrate(1, 0x40000);
	CHECK_EQ(be32(buffer, 16), uint32_t(0x01060000));
	CHECK_EQ(remb->getBitrate(), 0x40000u);
	// Max unsigned: mantissa loses low bits, value is rounded down
	remb->setBitrate(1, 0xFFFFFFFF);
	CHECK_EQ(remb->getBitrate(), 0x3FFFFu << 14);
	remb->setBitrate(0, 0);
	CHECK_EQ(be32(buffer, 16), uint32_t(0));
	CHECK_EQ(be16(buffer, 2), uint16_t(4));
}

TEST(RtcpRemb, getSSRC) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(2), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 2, 1000);
	buffer[20] = 0xAA;
	buffer[27] = 0xBB;
	CHECK_EQ(remb->getSSRC(0), uint32_t(0xAA000000));
	CHECK_EQ(remb->getSSRC(1), uint32_t(0x000000BB));
	CHECK_THROWS_AS(remb->getSSRC(2), std::out_of_range);
	CHECK_THROWS_AS(remb->getSSRC(-1), std::out_of_range);
}

TEST(RtcpRemb, setSSRC) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(2), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 2, 1000);
	remb->setSSRC(0, 0x11111111);
	remb->setSSRC(1, 0x22222222);
	CHECK_EQ(be32(buffer, 20), uint32_t(0x11111111));
	CHECK_EQ(be32(buffer, 24), uint32_t(0x22222222));
	CHECK_THROWS_AS(remb->setSSRC(2, 1), std::out_of_range);
	CHECK_THROWS_AS(remb->setSSRC(-1, 1), std::out_of_range);
}

TEST(RtcpRemb, hasValidId) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	CHECK(!remb->hasValidId());
	remb->preparePacket(1, 1, 1);
	CHECK(remb->hasValidId());
	buffer[15] = 'X';
	CHECK(!remb->hasValidId());
	buffer[15] = 'B';
	buffer[12] = 'r';
	CHECK(!remb->hasValidId());
}

TEST(RtcpRemb, getSSRCCount) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(3), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 3, 1000);
	CHECK_EQ(remb->getSSRCCount(), 3);
}

TEST(RtcpRemb, getSSRCCount_boundedByLength) {
	// Num SSRC field claims 255 but the length only covers 1: the count is clamped
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 1, 1000);
	buffer[16] = 0xFF;
	CHECK_EQ(remb->getSSRCCount(), 1);
	CHECK_THROWS_AS(remb->getSSRC(1), std::out_of_range);
	// Length too short for any SSRC (and smaller than the fixed part)
	for (uint16_t length = 0; length <= 4; ++length) {
		remb->header.header.setLength(length);
		CHECK_EQ(remb->getSSRCCount(), 0);
	}
	remb->header.header.setLength(0xFFFF);
	CHECK_EQ(remb->getSSRCCount(), 255);
}

TEST(RtcpRemb, getBitrate) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	buffer[16] = 0x01;
	buffer[17] = 0x08 | 0x03; // exp 2, mantissa high bits 0b11
	buffer[18] = 0xFF;
	buffer[19] = 0xFF;
	CHECK_EQ(remb->getBitrate(), 0x3FFFFu * 4u);
	CHECK_EQ(std::as_const(*remb).getBitrate(), 0x3FFFFu * 4u);
}

#if 0 // BUG: RtcpRemb::getBitrate converts pow(2, exp) to unsigned int: UB for exp >= 32 (exp is 6
      // bits on the wire)
TEST(RtcpRemb, getBitrate_largeExponent) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	buffer[16] = 0x01;
	buffer[17] = 0xFC; // exp 63
	buffer[19] = 0x01; // mantissa 1
	// 2^63 bps does not fit: expect saturation rather than an undefined conversion
	CHECK_EQ(remb->getBitrate(), std::numeric_limits<unsigned int>::max());
}
#endif

TEST(RtcpRemb, setSsrc) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(1), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 1, 1000);
	remb->setSsrc(0, 0x0A0B0C0D);
	CHECK_EQ(be32(buffer, 20), uint32_t(0x0A0B0C0D));
	CHECK_THROWS_AS(remb->setSsrc(1, 1), std::out_of_range);
	CHECK_THROWS_AS(remb->setSsrc(-1, 1), std::out_of_range);
}

TEST(RtcpRemb, getNumSSRC) {
	Bytes buffer(RtcpRemb::SizeWithSSRCs(2), 0);
	auto *remb = as<RtcpRemb>(buffer);
	remb->preparePacket(1, 2, 1000);
	CHECK_EQ(remb->getNumSSRC(), 2u);
	CHECK_EQ(std::as_const(*remb).getNumSSRC(), 2u);
}

// RtcpPli

TEST(RtcpPli, Size) { CHECK_EQ(RtcpPli::Size(), 12u); }

TEST(RtcpPli, preparePacket) {
	Bytes buffer(RtcpPli::Size(), 0);
	as<RtcpPli>(buffer)->preparePacket(0x01020304);
	CHECK_EQ(buffer,
	         (Bytes{0x81, 0xCE, 0x00, 0x02, 0x01, 0x02, 0x03, 0x04, 0x01, 0x02, 0x03, 0x04}));
}

TEST(RtcpPli, log) {
	Bytes buffer(RtcpPli::Size(), 0);
	as<RtcpPli>(buffer)->preparePacket(1);
	CHECK_NOTHROW(as<RtcpPli>(buffer)->log());
}

// RtcpFirFci

TEST(RtcpFirFci, getSSRC) {
	Bytes buffer = {0x01, 0x02, 0x03, 0x04, 0x05, 0, 0, 0};
	CHECK_EQ(as<RtcpFirFci>(buffer)->getSSRC(), uint32_t(0x01020304));
}

TEST(RtcpFirFci, getSeqNo) {
	Bytes buffer = {0x01, 0x02, 0x03, 0x04, 0x05, 0, 0, 0};
	CHECK_EQ(int(as<RtcpFirFci>(buffer)->getSeqNo()), 5);
}

TEST(RtcpFirFci, preparePacket) {
	Bytes buffer(8, 0xFF);
	as<RtcpFirFci>(buffer)->preparePacket(0xAABBCCDD, 0x7F);
	CHECK_EQ(buffer, (Bytes{0xAA, 0xBB, 0xCC, 0xDD, 0x7F, 0, 0, 0}));
}

// RtcpFir

TEST(RtcpFir, SizeWithFcis) {
	CHECK_EQ(RtcpFir::SizeWithFcis(1), sizeof(RtcpFir));
	CHECK_EQ(RtcpFir::SizeWithFcis(1), size_t(20));
	CHECK_EQ(RtcpFir::SizeWithFcis(3), size_t(36));
	CHECK_EQ(RtcpFir::SizeWithFcis(0), size_t(12));
}

namespace {

Bytes firTwoFcis() {
	std::vector<RtcpFirFci> fcis(2);
	fcis[0].preparePacket(0x11111111, 1);
	fcis[1].preparePacket(0x22222222, 2);
	Bytes buffer(RtcpFir::SizeWithFcis(2), 0);
	as<RtcpFir>(buffer)->preparePacket(0x0A0B0C0D, fcis);
	return buffer;
}

} // namespace

TEST(RtcpFir, getFciCount) {
	auto buffer = firTwoFcis();
	CHECK_EQ(as<RtcpFir>(buffer)->getFciCount(), 2);
	as<RtcpFir>(buffer)->header.header.setLength(2);
	CHECK_EQ(as<RtcpFir>(buffer)->getFciCount(), 0);
}

TEST(RtcpFir, getFciCount_lengthTooShort) {
	// (lengthInBytes() - 12) wraps around for length < 2; the truncated int happens to be -1
	auto buffer = firTwoFcis();
	auto *fir = as<RtcpFir>(buffer);
	fir->header.header.setLength(0);
	CHECK_LE(fir->getFciCount(), 0);
	CHECK(fir->getFci(0) == nullptr);
	fir->header.header.setLength(1);
	CHECK_LE(fir->getFciCount(), 0);
	CHECK(fir->getFci(0) == nullptr);
}

TEST(RtcpFir, getFci) {
	auto buffer = firTwoFcis();
	const auto *fir = as<RtcpFir>(buffer);
	CHECK_EQ(fir->getFci(0)->getSSRC(), uint32_t(0x11111111));
	CHECK_EQ(int(fir->getFci(1)->getSeqNo()), 2);
	CHECK_EQ(offsetIn(buffer, fir->getFci(1)), ptrdiff_t(20));
	CHECK(fir->getFci(2) == nullptr);
	CHECK(fir->getFci(-1) == nullptr);
}

TEST(RtcpFir, preparePacket) {
	auto buffer = firTwoFcis();
	CHECK_EQ(buffer,
	         (Bytes{0x84, 0xCE, 0x00, 0x06, 0x0A, 0x0B, 0x0C, 0x0D, 0,    0,    0, 0, 0x11, 0x11,
	                0x11, 0x11, 1,    0,    0,    0,    0x22, 0x22, 0x22, 0x22, 2, 0, 0,    0}));
	CHECK_EQ(as<RtcpFir>(buffer)->header.header.lengthInBytes(), buffer.size());
}

TEST(RtcpFir, log) {
	auto buffer = firTwoFcis();
	CHECK_NOTHROW(as<RtcpFir>(buffer)->log());
}

// RtcpNackPart

TEST(RtcpNackPart, pid) {
	Bytes buffer = {0x12, 0x34, 0x56, 0x78};
	CHECK_EQ(as<RtcpNackPart>(buffer)->pid(), uint16_t(0x1234));
}

TEST(RtcpNackPart, blp) {
	Bytes buffer = {0x12, 0x34, 0x56, 0x78};
	CHECK_EQ(as<RtcpNackPart>(buffer)->blp(), uint16_t(0x5678));
}

TEST(RtcpNackPart, setPid) {
	Bytes buffer(4, 0);
	as<RtcpNackPart>(buffer)->setPid(0xABCD);
	CHECK_EQ(buffer, (Bytes{0xAB, 0xCD, 0, 0}));
}

TEST(RtcpNackPart, setBlp) {
	Bytes buffer(4, 0);
	as<RtcpNackPart>(buffer)->setBlp(0xABCD);
	CHECK_EQ(buffer, (Bytes{0, 0, 0xAB, 0xCD}));
}

TEST(RtcpNackPart, getSequenceNumbers) {
	Bytes buffer(4, 0);
	auto *part = as<RtcpNackPart>(buffer);
	part->setPid(100);
	part->setBlp(0b101);
	CHECK_EQ(part->getSequenceNumbers(), (std::vector<uint16_t>{100, 101, 103}));
	part->setBlp(0);
	CHECK_EQ(part->getSequenceNumbers(), (std::vector<uint16_t>{100}));
}

TEST(RtcpNackPart, getSequenceNumbers_allBitsAndWraparound) {
	Bytes buffer(4, 0);
	auto *part = as<RtcpNackPart>(buffer);
	part->setPid(65530);
	part->setBlp(0xFFFF);
	auto numbers = part->getSequenceNumbers();
	CHECK_EQ(numbers.size(), size_t(17));
	CHECK_EQ(numbers.front(), uint16_t(65530));
	CHECK_EQ(numbers[5], uint16_t(65535));
	CHECK_EQ(numbers[6], uint16_t(0));
	CHECK_EQ(numbers.back(), uint16_t(10));
	part->setBlp(0x8000);
	CHECK_EQ(part->getSequenceNumbers(), (std::vector<uint16_t>{65530, 10}));
}

// RtcpNack

TEST(RtcpNack, Size) {
	CHECK_EQ(RtcpNack::Size(0), 12u);
	CHECK_EQ(RtcpNack::Size(1), 16u);
	CHECK_EQ(RtcpNack::Size(10), 52u);
}

TEST(RtcpNack, getSeqNoCount) {
	Bytes buffer(RtcpNack::Size(3), 0);
	auto *nack = as<RtcpNack>(buffer);
	nack->preparePacket(1, 3);
	CHECK_EQ(nack->getSeqNoCount(), 3u);
	nack->header.header.setLength(2);
	CHECK_EQ(nack->getSeqNoCount(), 0u);
	nack->header.header.setLength(1);
	CHECK_EQ(nack->getSeqNoCount(), 0u);
	nack->header.header.setLength(0);
	CHECK_EQ(nack->getSeqNoCount(), 0u);
	// The count is derived from the length field only; callers must bound it by the buffer
	nack->header.header.setLength(0xFFFF);
	CHECK_EQ(nack->getSeqNoCount(), 0xFFFDu);
}

TEST(RtcpNack, preparePacket) {
	Bytes buffer(RtcpNack::Size(2), 0xFF);
	as<RtcpNack>(buffer)->preparePacket(0x01020304, 2);
	CHECK_EQ(int(buffer[0]), 0x81);
	CHECK_EQ(int(buffer[1]), 205);
	CHECK_EQ(be16(buffer, 2), uint16_t(4));
	CHECK_EQ(be32(buffer, 4), uint32_t(0x01020304));
	CHECK_EQ(be32(buffer, 8), uint32_t(0x01020304));
	CHECK_EQ(as<RtcpNack>(buffer)->header.header.lengthInBytes(), buffer.size());
}

TEST(RtcpNack, addMissingPacket) {
	Bytes buffer(RtcpNack::Size(4), 0);
	auto *nack = as<RtcpNack>(buffer);
	unsigned int fciCount = 0;
	uint16_t fciPid = 0;
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 100));
	CHECK_EQ(fciCount, 1u);
	CHECK_EQ(fciPid, uint16_t(100));
	CHECK(!nack->addMissingPacket(&fciCount, &fciPid, 101));
	CHECK(!nack->addMissingPacket(&fciCount, &fciPid, 116));
	CHECK_EQ(nack->parts[0].pid(), uint16_t(100));
	CHECK_EQ(nack->parts[0].blp(), uint16_t(0x8001));
	// Just outside the bitmask window: new FCI
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 117));
	CHECK_EQ(fciCount, 2u);
	CHECK_EQ(nack->parts[1].pid(), uint16_t(117));
	CHECK_EQ(nack->parts[1].blp(), uint16_t(0));
	// Lower than the current PID: new FCI
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 50));
	CHECK_EQ(fciCount, 3u);
	CHECK_EQ(fciPid, uint16_t(50));

	nack->preparePacket(1, fciCount);
	CHECK_EQ(nack->getSeqNoCount(), 3u);
	std::vector<uint16_t> all;
	for (unsigned int i = 0; i < fciCount; ++i)
		for (auto n : nack->parts[i].getSequenceNumbers())
			all.push_back(n);
	CHECK_EQ(all, (std::vector<uint16_t>{100, 101, 116, 117, 50}));
}

TEST(RtcpNack, addMissingPacket_wraparound) {
	// Sequence number wraparound is not handled as a continuation: it starts a new FCI
	Bytes buffer(RtcpNack::Size(2), 0);
	auto *nack = as<RtcpNack>(buffer);
	unsigned int fciCount = 0;
	uint16_t fciPid = 0;
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 65535));
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 0));
	CHECK_EQ(fciCount, 2u);
}

#if 0 // BUG: RtcpNack::addMissingPacket with missingPacket == *fciPID shifts by -1 (UB)
TEST(RtcpNack, addMissingPacket_duplicate) {
	Bytes buffer(RtcpNack::Size(2), 0);
	auto *nack = as<RtcpNack>(buffer);
	unsigned int fciCount = 0;
	uint16_t fciPid = 0;
	CHECK(nack->addMissingPacket(&fciCount, &fciPid, 100));
	CHECK(!nack->addMissingPacket(&fciCount, &fciPid, 100)); // 1u << (100 - 101)
	CHECK_EQ(nack->parts[0].blp(), uint16_t(0));
}
#endif

// RtcpApp

TEST(RtcpApp, SizeWithData) {
	CHECK_EQ(RtcpApp::SizeWithData(0), size_t(12));
	CHECK_EQ(RtcpApp::SizeWithData(8), size_t(20));
}

namespace {

Bytes appPacket() {
	Bytes buffer(RtcpApp::SizeWithData(4), 0);
	as<RtcpApp>(buffer)->preparePacket(0x01020304, {'T', 'E', 'S', 'T'}, 5, 4);
	buffer[12] = 'd';
	buffer[13] = 'a';
	buffer[14] = 't';
	buffer[15] = 'a';
	return buffer;
}

} // namespace

TEST(RtcpApp, ssrc) {
	auto buffer = appPacket();
	CHECK_EQ(as<RtcpApp>(buffer)->ssrc(), uint32_t(0x01020304));
}

TEST(RtcpApp, subtype) {
	auto buffer = appPacket();
	CHECK_EQ(int(as<RtcpApp>(buffer)->subtype()), 5);
}

TEST(RtcpApp, name) {
	auto buffer = appPacket();
	CHECK(as<RtcpApp>(buffer)->name() == (RtcpAppName{'T', 'E', 'S', 'T'}));
}

TEST(RtcpApp, data) {
	auto buffer = appPacket();
	CHECK_EQ(offsetIn(buffer, as<RtcpApp>(buffer)->data()), ptrdiff_t(12));
	CHECK_EQ(string(as<RtcpApp>(buffer)->data(), 4), string("data"));
}

TEST(RtcpApp, dataSize) {
	auto buffer = appPacket();
	auto *app = as<RtcpApp>(buffer);
	CHECK_EQ(app->dataSize(), size_t(4));
	app->header.setLength(2);
	CHECK_EQ(app->dataSize(), size_t(0));
	app->header.setLength(0);
	CHECK_EQ(app->dataSize(), size_t(0));
	app->header.setLength(0xFFFF);
	CHECK_EQ(app->dataSize(), size_t(262144 - 12));
}

TEST(RtcpApp, preparePacket) {
	auto buffer = appPacket();
	CHECK_EQ(buffer, (Bytes{0x85, 0xCC, 0x00, 0x03, 0x01, 0x02, 0x03, 0x04, 'T', 'E', 'S', 'T', 'd',
	                        'a', 't', 'a'}));
	Bytes empty(RtcpApp::SizeWithData(0), 0);
	as<RtcpApp>(empty)->preparePacket(1, {'A', 'B', 'C', 'D'}, 0, 0);
	CHECK_EQ(be16(empty, 2), uint16_t(2));
	CHECK_EQ(as<RtcpApp>(empty)->dataSize(), size_t(0));
}

TEST(RtcpApp, setSSRC) {
	auto buffer = appPacket();
	as<RtcpApp>(buffer)->setSSRC(0xFFEEDDCC);
	CHECK_EQ(be32(buffer, 4), uint32_t(0xFFEEDDCC));
}

TEST(RtcpApp, setName) {
	auto buffer = appPacket();
	as<RtcpApp>(buffer)->setName({'a', 'b', 'c', 'd'});
	CHECK_EQ(string(reinterpret_cast<char *>(buffer.data() + 8), 4), string("abcd"));
}

TEST(RtcpApp, log) {
	auto buffer = appPacket();
	CHECK_NOTHROW(as<RtcpApp>(buffer)->log());
}

// RtpRtx

TEST(RtpRtx, getOriginalSeqNo) {
	auto buffer = rtxPacket();
	CHECK_EQ(as<RtpRtx>(buffer)->getOriginalSeqNo(buffer.size()), uint16_t(0x0042));
}

TEST(RtpRtx, getOriginalSeqNo_truncated) {
	auto buffer = rtxPacket();
	const auto *rtx = as<RtpRtx>(buffer);
	CHECK_EQ(rtx->getOriginalSeqNo(14), uint16_t(0x0042));
	CHECK_THROWS_AS(rtx->getOriginalSeqNo(13), std::out_of_range);
	CHECK_THROWS_AS(rtx->getOriginalSeqNo(12), std::out_of_range);
	CHECK_THROWS_AS(rtx->getOriginalSeqNo(4), std::out_of_range);
}

TEST(RtpRtx, getOriginalSeqNo_extensionLengthPastEnd) {
	Bytes buffer = {0x90, 0x61, 0x00, 0x01, 0,    0,    0,    0,    0,    0,
	                0,    1,    0xBE, 0xDE, 0xFF, 0xFF, 0x00, 0x42, 0x00, 0x00};
	const auto *rtx = as<RtpRtx>(buffer);
	CHECK_THROWS_AS(rtx->getOriginalSeqNo(buffer.size()), std::out_of_range);
	CHECK_THROWS_AS(rtx->getBodySize(buffer.size()), std::out_of_range);
}

TEST(RtpRtx, getSize) {
	auto buffer = rtxPacket();
	CHECK_EQ(as<RtpRtx>(buffer)->getSize(buffer.size()), size_t(14));
	auto extended = rtpWithExtension();
	extended[1] = 97;
	CHECK_EQ(as<RtpRtx>(extended)->getSize(extended.size()), size_t(26));
}

TEST(RtpRtx, getBodySize) {
	auto buffer = rtxPacket();
	CHECK_EQ(as<RtpRtx>(buffer)->getBodySize(buffer.size()), size_t(4));
	CHECK_EQ(as<RtpRtx>(buffer)->getBodySize(14), size_t(0));
	CHECK_THROWS_AS(as<RtpRtx>(buffer)->getBodySize(13), std::out_of_range);
}

TEST(RtpRtx, getBody) {
	auto buffer = rtxPacket();
	CHECK_EQ(offsetIn(buffer, as<RtpRtx>(buffer)->getBody(buffer.size())), ptrdiff_t(14));
	CHECK_EQ(offsetIn(buffer, asConst<RtpRtx>(buffer)->getBody(buffer.size())), ptrdiff_t(14));
	CHECK_THROWS_AS(as<RtpRtx>(buffer)->getBody(11), std::out_of_range);
	CHECK_THROWS_AS(asConst<RtpRtx>(buffer)->getBody(11), std::out_of_range);
}

TEST(RtpRtx, normalizePacket) {
	auto buffer = rtxPacket();
	auto newSize = as<RtpRtx>(buffer)->normalizePacket(buffer.size(), 0xCAFEBABE, 96);
	CHECK_EQ(newSize, size_t(16));
	buffer.resize(newSize);
	CHECK_EQ(buffer, (Bytes{0x80, 0xE0, 0x00, 0x42, 0x00, 0x00, 0x00, 0x09, 0xCA, 0xFE, 0xBA, 0xBE,
	                        'a', 'b', 'c', 'd'}));
}

TEST(RtpRtx, normalizePacket_withExtension) {
	auto buffer = rtpWithExtension();
	buffer[1] = 0x61;
	// Payload starts with OSN 0xAABB, then 1 byte
	auto newSize = as<RtpRtx>(buffer)->normalizePacket(buffer.size(), 0x01020304, 100);
	CHECK_EQ(newSize, buffer.size() - 2);
	auto *header = as<RtpHeader>(buffer);
	CHECK_EQ(header->seqNumber(), uint16_t(0xAABB));
	CHECK_EQ(header->ssrc(), uint32_t(0x01020304));
	CHECK_EQ(int(header->payloadType()), 100);
	CHECK_EQ(int(buffer[24]), 0xCC);
	CHECK_EQ(header->getBodySize(newSize), size_t(1));
}

TEST(RtpRtx, normalizePacket_tooSmall) {
	auto buffer = rtxPacket();
	CHECK_THROWS_AS(as<RtpRtx>(buffer)->normalizePacket(13, 1, 96), std::invalid_argument);
	CHECK_THROWS_AS(as<RtpRtx>(buffer)->normalizePacket(8, 1, 96), std::out_of_range);
	CHECK_EQ(as<RtpRtx>(buffer)->normalizePacket(14, 1, 96), size_t(12));
}

TEST(RtpRtx, copyTo) {
	auto buffer = rtxPacket();
	Bytes dest(buffer.size(), 0xEE);
	auto size = asConst<RtpRtx>(buffer)->copyTo(as<RtpHeader>(dest), buffer.size(), 96);
	// Current behaviour: returns totalSize (not totalSize - 2) and keeps the RTX SSRC
	CHECK_EQ(size, buffer.size());
	CHECK_EQ(Bytes(dest.begin(), dest.begin() + 16),
	         (Bytes{0x80, 0xE0, 0x00, 0x42, 0x00, 0x00, 0x00, 0x09, 0x0B, 0xAD, 0xF0, 0x0D, 'a',
	                'b', 'c', 'd'}));
	// Source is unchanged
	CHECK_EQ(buffer, rtxPacket());
}

TEST(RtpRtx, copyTo_tooSmall) {
	auto buffer = rtxPacket();
	Bytes dest(buffer.size(), 0);
	CHECK_THROWS_AS(asConst<RtpRtx>(buffer)->copyTo(as<RtpHeader>(dest), 13, 96),
	                std::invalid_argument);
}

#if 0 // BUG: RtpRtx::copyTo returns totalSize although the copied packet is totalSize - 2 bytes
TEST(RtpRtx, copyTo_returnsNewSize) {
	auto buffer = rtxPacket();
	Bytes dest(buffer.size(), 0);
	CHECK_EQ(asConst<RtpRtx>(buffer)->copyTo(as<RtpHeader>(dest), buffer.size(), 96),
	         buffer.size() - 2);
}
#endif
