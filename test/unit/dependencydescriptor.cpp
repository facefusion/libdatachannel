/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/dependencydescriptor.hpp"

#include <limits>
#include <stdexcept>

using namespace rtc;

namespace {

using DTI = DecodeTargetIndication;

// "1 0110" -> bit count and bytes, MSB first, zero-padded to a byte boundary
struct Bits {
	size_t count = 0;
	binary data;
};

Bits parseBits(const string &text) {
	Bits bits;
	for (char c : text) {
		if (c != '0' && c != '1')
			continue;
		if (bits.count % 8 == 0)
			bits.data.push_back(byte(0));
		if (c == '1')
			bits.data.back() |= byte(uint8_t(0x80 >> (bits.count % 8)));
		++bits.count;
	}
	return bits;
}

string toBits(uint64_t value, size_t width) {
	string result;
	for (size_t i = width; i-- > 0;)
		result += ((value >> i) & 1) ? '1' : '0';
	return result;
}

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

FrameDependencyTemplate makeTemplate(int spatialId, int temporalId, std::vector<DTI> dtis,
                                     std::vector<int> fdiffs, std::vector<int> chains) {
	FrameDependencyTemplate t;
	t.spatialId = spatialId;
	t.temporalId = temporalId;
	t.decodeTargetIndications = std::move(dtis);
	t.frameDiffs = std::move(fdiffs);
	t.chainDiffs = std::move(chains);
	return t;
}

// One decode target, no chains, a single template
DependencyDescriptorContext simpleContext() {
	DependencyDescriptorContext context;
	context.structure.templateIdOffset = 0;
	context.structure.decodeTargetCount = 1;
	context.structure.chainCount = 0;
	context.structure.templates = {makeTemplate(0, 0, {DTI::Switch}, {}, {})};
	context.descriptor.startOfFrame = true;
	context.descriptor.endOfFrame = true;
	context.descriptor.frameNumber = 0x1234;
	context.descriptor.dependencyTemplate = context.structure.templates[0];
	context.descriptor.structureAttached = false;
	return context;
}

// Two decode targets, one chain, two temporal layers, a render resolution
DependencyDescriptorContext layeredContext() {
	DependencyDescriptorContext context;
	auto &s = context.structure;
	s.templateIdOffset = 5;
	s.decodeTargetCount = 2;
	s.chainCount = 1;
	s.decodeTargetProtectedBy = {0, 0};
	s.resolutions = {{320, 180}};
	s.templates = {makeTemplate(0, 0, {DTI::Switch, DTI::Switch}, {}, {0}),
	               makeTemplate(0, 1, {DTI::NotPresent, DTI::Discardable}, {1}, {1})};
	context.activeChains.set(0);
	context.descriptor.startOfFrame = true;
	context.descriptor.endOfFrame = false;
	context.descriptor.frameNumber = 0xFFFF;
	context.descriptor.structureAttached = true;
	context.descriptor.activeDecodeTargetsBitmask = 0b01;
	context.descriptor.dependencyTemplate =
	    makeTemplate(0, 1, {DTI::Required, DTI::NotPresent}, {2, 20, 300}, {5});
	return context;
}

// The buffer gets one byte of slack: BitWriter touches the byte after a write that ends on a
// byte boundary (see BitWriter.write_endsAtBufferEnd)
binary writeAll(const DependencyDescriptorWriter &writer) {
	auto size = writer.getSize();
	binary buffer(size + 1, byte(0xAA));
	writer.writeTo(buffer.data(), size);
	CHECK_EQ(buffer.back(), byte(0xAA));
	buffer.pop_back();
	return buffer;
}

binary prefix(const binary &buffer, size_t size) { return {buffer.begin(), buffer.begin() + size}; }

} // namespace

// BitWriter

TEST(BitWriter, fromSizeBits) {
	binary buffer(3, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 16);
	CHECK_EQ(writer.getWrittenBits(), size_t(0));
	CHECK(writer.write(0xABCD, 16));
	CHECK_EQ(prefix(buffer, 2), bytes({0xAB, 0xCD}));
	CHECK(!writer.write(1, 1));
}

TEST(BitWriter, fromSizeBits_withOffset) {
	// sizeBits is an absolute limit that includes the initial offset
	binary buffer(2, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 4, 16);
	CHECK(writer.write(0xF, 4));
	CHECK_EQ(buffer, bytes({0x0F, 0x00}));
	CHECK_EQ(writer.getWrittenBits(), size_t(4));
	CHECK(writer.write(0xA5, 8));
	CHECK_EQ(buffer, bytes({0x0F, 0xA5}));
	CHECK(!writer.write(0, 1));
	CHECK_EQ(writer.getWrittenBits(), size_t(12));
}

TEST(BitWriter, fromNull) {
	auto writer = BitWriter::fromNull();
	CHECK(writer.write(0, 3));
	CHECK(writer.write(~0ull, 64));
	CHECK(writer.write(0x12345, 21));
	CHECK_EQ(writer.getWrittenBits(), size_t(88));
	CHECK(writer.writeNonSymmetric(4, 5));
	CHECK_EQ(writer.getWrittenBits(), size_t(91));
}

TEST(BitWriter, getWrittenBits) {
	binary buffer(4, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 32);
	CHECK(writer.write(1, 1));
	CHECK_EQ(writer.getWrittenBits(), size_t(1));
	CHECK(writer.write(0, 0));
	CHECK_EQ(writer.getWrittenBits(), size_t(1));
	CHECK(writer.write(0x3FF, 10));
	CHECK_EQ(writer.getWrittenBits(), size_t(11));
	CHECK(!writer.write(0, 22));
	CHECK_EQ(writer.getWrittenBits(), size_t(11));
}

TEST(BitWriter, write) {
	binary buffer(3, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 24);
	CHECK(writer.write(0b101, 3));
	CHECK(writer.write(0x1FF, 9)); // crosses a byte boundary
	CHECK(writer.write(0b0110, 4));
	CHECK(writer.write(0x81, 8));
	CHECK_EQ(buffer, parseBits("101 111111111 0110 10000001").data);
}

TEST(BitWriter, write_preservesSurroundingBits) {
	binary buffer = bytes({0xFF, 0xFF});
	auto writer = BitWriter::fromSizeBits(buffer.data(), 3, 16);
	CHECK(writer.write(0, 6));
	CHECK_EQ(buffer, bytes({0xE0, 0x7F}));
}

TEST(BitWriter, write_64Bits) {
	binary buffer(9, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 4, 72);
	CHECK(writer.write(0x0123456789ABCDEFull, 64));
	CHECK_EQ(buffer, bytes({0x00, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0}));
	CHECK(writer.write(0xF, 4));
	CHECK_EQ(std::to_integer<int>(buffer[8]), 0xFF);
}

TEST(BitWriter, write_highBitsShiftedOut) {
	// Bits above the width end up shifted out of the byte when the write ends mid-byte
	binary buffer(1, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 8);
	CHECK(writer.write(0xFFF0, 4));
	CHECK_EQ(buffer, bytes({0x00}));
}

#if 0 // BUG: BitWriter::write does not mask the value to `bits`: excess high bits overwrite earlier
      // bits of the byte
TEST(BitWriter, write_highBitsCorruptPreviousBits) {
	binary buffer = bytes({0xA0});
	auto writer = BitWriter::fromSizeBits(buffer.data(), 4, 8);
	CHECK(writer.write(0xF5, 4)); // only 0x5 should be written to the low nibble
	CHECK_EQ(buffer, bytes({0xA5})); // currently 0xF5
}
#endif

#if 0 // BUG: BitWriter::write bounds check `mOffset + bits > mSize` overflows for huge bit counts
      // -> heap overflow
TEST(BitWriter, write_hugeBitCount) {
	binary buffer(2, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 16);
	CHECK(writer.write(1, 1));
	// 1 + SIZE_MAX wraps to 0, so the check passes and ~2^61 bytes are written
	CHECK(!writer.write(0, std::numeric_limits<size_t>::max()));
	// Same through writeNonSymmetric(v, 0): w == 0 so write(v, w - 1) == write(v, SIZE_MAX)
	CHECK(!writer.writeNonSymmetric(0, 0));
}
#endif

TEST(BitWriter, writeNonSymmetric) {
	// n == 5: w == 3, m == 3 -> values 0..2 use 2 bits, 3..4 use 3 bits (v + m)
	auto bitsFor = [](uint64_t v, uint64_t n) {
		auto writer = BitWriter::fromNull();
		CHECK(writer.writeNonSymmetric(v, n));
		return writer.getWrittenBits();
	};
	CHECK_EQ(bitsFor(0, 5), size_t(2));
	CHECK_EQ(bitsFor(2, 5), size_t(2));
	CHECK_EQ(bitsFor(3, 5), size_t(3));
	CHECK_EQ(bitsFor(4, 5), size_t(3));
	CHECK_EQ(bitsFor(0, 1), size_t(0));
	CHECK_EQ(bitsFor(0, 2), size_t(1));
	CHECK_EQ(bitsFor(1, 2), size_t(1));
	CHECK_EQ(bitsFor(7, 8), size_t(3));

	binary buffer(1, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 8);
	CHECK(writer.writeNonSymmetric(1, 5)); // 01
	CHECK(writer.writeNonSymmetric(3, 5)); // 110
	CHECK(writer.writeNonSymmetric(4, 5)); // 111
	CHECK_EQ(buffer, parseBits("01 110 111").data);
	CHECK(!writer.writeNonSymmetric(0, 3));
}

TEST(BitWriter, writePartialByte) {
	// Exercised through write(): partial head, whole bytes, partial tail
	binary buffer(4, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 7, 24);
	CHECK(writer.write(0x1FFFF, 17));
	CHECK_EQ(prefix(buffer, 3), bytes({0x01, 0xFF, 0xFF}));
}

#if 0 // BUG: BitWriter::write accesses the byte after the written range when a multi-byte write
      // ends on a byte boundary
TEST(BitWriter, write_endsAtBufferEnd) {
	// Head partial byte, whole bytes, then writePartialByte(p, 0, v, 0) still does *p = (*p & mask)
	// with p one past the end -> heap-buffer-overflow (1-byte read + write). Hit by every
	// DependencyDescriptorWriter::writeTo() into an exactly sized buffer (RtpPacketizer does this).
	binary buffer(2, byte(0));
	auto writer = BitWriter::fromSizeBits(buffer.data(), 0, 16);
	CHECK(writer.write(0xABCD, 16));
	// Zero-bit write at the very end also dereferences mBuf + mSize / 8
	CHECK(writer.write(0, 0));
}

TEST(DependencyDescriptorWriter, writeTo_exactSizeBuffer) {
	auto context = simpleContext();
	DependencyDescriptorWriter writer(context);
	binary buffer(writer.getSize());
	writer.writeTo(buffer.data(), buffer.size()); // frame number write ends at byte 3 of 3
	CHECK_EQ(buffer, bytes({0xC0, 0x12, 0x34}));
}
#endif

// DependencyDescriptorWriter

TEST(DependencyDescriptorWriter, constructor) {
	auto context = simpleContext();
	DependencyDescriptorWriter writer(context);
	// The writer keeps references to the context: later changes are visible
	context.descriptor.frameNumber = 0x0102;
	CHECK_EQ(writeAll(writer), bytes({0xC0, 0x01, 0x02}));
}

TEST(DependencyDescriptorWriter, getSizeBits) {
	auto context = simpleContext();
	CHECK_EQ(DependencyDescriptorWriter(context).getSizeBits(), size_t(24));
	context.descriptor.structureAttached = true;
	CHECK_EQ(DependencyDescriptorWriter(context).getSizeBits(), size_t(47));
	auto layered = layeredContext();
	CHECK_EQ(DependencyDescriptorWriter(layered).getSizeBits(), size_t(148));
}

TEST(DependencyDescriptorWriter, getSize) {
	auto context = simpleContext();
	CHECK_EQ(DependencyDescriptorWriter(context).getSize(), size_t(3));
	context.descriptor.structureAttached = true;
	CHECK_EQ(DependencyDescriptorWriter(context).getSize(), size_t(6));
	auto layered = layeredContext();
	CHECK_EQ(DependencyDescriptorWriter(layered).getSize(), size_t(19));
}

TEST(DependencyDescriptorWriter, writeTo) {
	auto context = simpleContext();
	CHECK_EQ(writeAll(DependencyDescriptorWriter(context)), bytes({0xC0, 0x12, 0x34}));
}

TEST(DependencyDescriptorWriter, writeTo_structureAttached) {
	auto context = simpleContext();
	context.descriptor.structureAttached = true;
	auto expected = parseBits("1 1 000000 " + toBits(0x1234, 16) +
	                          " 1 0 0 0 0"    // extended flags
	                          " 000000 00000" // template id offset, decode targets - 1
	                          " 11"           // no more layers
	                          " 10"           // template dti: switch
	                          " 0"            // no fdiffs
	                          " 0"            // chain count 0 (non-symmetric, n = 2)
	                          " 0");          // no resolutions
	CHECK_EQ(expected.count, size_t(47));
	CHECK_EQ(writeAll(DependencyDescriptorWriter(context)), expected.data);
}

TEST(DependencyDescriptorWriter, writeTo_bufferTooSmall) {
	auto context = simpleContext();
	DependencyDescriptorWriter writer(context);
	binary buffer(2, byte(0));
	CHECK_THROWS_AS(writer.writeTo(buffer.data(), buffer.size()), std::logic_error);
	CHECK_THROWS_AS(writer.writeTo(nullptr, 0), std::logic_error);
}

TEST(DependencyDescriptorWriter, writeTo_largerBufferUntouchedTail) {
	auto context = simpleContext();
	binary buffer(5, byte(0xEE));
	DependencyDescriptorWriter(context).writeTo(buffer.data(), buffer.size());
	CHECK_EQ(buffer, bytes({0xC0, 0x12, 0x34, 0xEE, 0xEE}));
}

TEST(DependencyDescriptorWriter, doWriteTo) {
	auto context = layeredContext();
	auto expected =
	    parseBits("1 0 000110 " + toBits(0xFFFF, 16) +
		          " 1 1 1 1 1"    // structure, active targets, custom dtis/fdiffs/chains
		          " 000101 00001" // template id offset 5, 2 decode targets
		          " 01 11"        // next temporal layer, no more layers
		          " 10 10  00 01" // template dtis
		          " 0  1 0000 0"  // template fdiffs: none / {1}
		          " 10"           // chain count 1 (non-symmetric, n = 3)
		          " 0000 0001"    // template chain diffs (protectedBy needs 0 bits)
		          " 1 " +
		          toBits(319, 16) + toBits(179, 16) +          // render resolution
		          " 01"                                        // active decode targets bitmask
		          " 11 00"                                     // frame dtis
		          " 01 0001  10 00010011  11 000100101011  00" // frame fdiffs 2, 20, 300
		          " 00000101");                                // frame chain diff 5
	CHECK_EQ(expected.count, size_t(148));
	CHECK_EQ(writeAll(DependencyDescriptorWriter(context)), expected.data);
}

TEST(DependencyDescriptorWriter, doWriteTo_picksSmallestTemplate) {
	auto context = simpleContext();
	auto &templates = context.structure.templates;
	templates = {makeTemplate(0, 0, {DTI::Switch}, {1}, {}),
	             makeTemplate(0, 0, {DTI::Switch}, {2}, {}),
	             makeTemplate(0, 0, {DTI::Switch}, {3}, {})};
	context.descriptor.dependencyTemplate = templates[1];
	auto data = writeAll(DependencyDescriptorWriter(context));
	CHECK_EQ(data, parseBits("1 1 000001 " + toBits(0x1234, 16)).data);
	// No exact match: first template of the layer is used with custom fdiffs
	context.descriptor.dependencyTemplate.frameDiffs = {4};
	auto custom = writeAll(DependencyDescriptorWriter(context));
	CHECK_EQ(custom,
	         parseBits("1 1 000000 " + toBits(0x1234, 16) + " 0 0 0 1 0" + " 01 0011 00").data);
}

TEST(DependencyDescriptorWriter, doWriteTo_templateIdWraps) {
	auto context = simpleContext();
	context.structure.templateIdOffset = 63;
	context.structure.templates.push_back(makeTemplate(0, 0, {DTI::Required}, {}, {}));
	context.descriptor.dependencyTemplate = context.structure.templates[1];
	CHECK_EQ(writeAll(DependencyDescriptorWriter(context)), bytes({0xC0, 0x12, 0x34}));
}

TEST(DependencyDescriptorWriter, doWriteTo_activeDecodeTargets) {
	auto context = simpleContext();
	// Without the structure, a bitmask is always sent
	context.descriptor.startOfFrame = false;
	context.descriptor.activeDecodeTargetsBitmask = 1;
	CHECK_EQ(writeAll(DependencyDescriptorWriter(context)),
	         parseBits("0 1 000000 " + toBits(0x1234, 16) + " 0 1 0 0 0 1").data);
	// With the structure attached, an all-active bitmask is implied and omitted
	context.descriptor.startOfFrame = true;
	context.descriptor.structureAttached = true;
	auto data = writeAll(DependencyDescriptorWriter(context));
	CHECK_EQ(std::to_integer<int>(data[3]) & 0x40, 0);
}

TEST(DependencyDescriptorWriter, doWriteTo_noMatchingTemplate) {
	auto context = simpleContext();
	context.descriptor.dependencyTemplate.spatialId = 1;
	DependencyDescriptorWriter writer(context);
	CHECK_THROWS_AS(writer.getSizeBits(), std::logic_error);
	CHECK_THROWS_AS(writer.getSize(), std::logic_error);
	binary buffer(16);
	CHECK_THROWS_AS(writer.writeTo(buffer.data(), buffer.size()), std::logic_error);
	context.structure.templates.clear();
	CHECK_THROWS_AS(writer.getSizeBits(), std::logic_error);
}

TEST(DependencyDescriptorWriter, doWriteTo_invalidLayer) {
	auto context = simpleContext();
	context.descriptor.structureAttached = true;
	context.structure.templates.push_back(makeTemplate(0, 2, {DTI::Switch}, {}, {}));
	CHECK_THROWS_AS(DependencyDescriptorWriter(context).getSizeBits(), std::logic_error);
	context.structure.templates.back() = makeTemplate(2, 0, {DTI::Switch}, {}, {});
	CHECK_THROWS_AS(DependencyDescriptorWriter(context).getSizeBits(), std::logic_error);
	// Spatial layer switch to the next layer with temporal id 0 is fine
	context.structure.templates.back() = makeTemplate(1, 0, {DTI::Switch}, {}, {});
	CHECK_NOTHROW(DependencyDescriptorWriter(context).getSizeBits());
}

#if 0 // BUG: calculate_match indexes descriptor chainDiffs[i] for i < chainCount without checking
      // its size (heap OOB read)
TEST(DependencyDescriptorWriter, doWriteTo_missingChainDiffs) {
	auto context = layeredContext();
	context.descriptor.dependencyTemplate.chainDiffs.clear();
	CHECK_THROWS_AS(DependencyDescriptorWriter(context).getSizeBits(), std::logic_error);
}
#endif

TEST(DependencyDescriptorWriter, writeBits) {
	// Private helper: throws when the BitWriter rejects the write (exercised through writeTo)
	auto context = layeredContext();
	DependencyDescriptorWriter writer(context);
	binary buffer(writer.getSize());
	CHECK_THROWS_AS(writer.writeTo(buffer.data(), buffer.size() - 1), std::logic_error);
}

TEST(DependencyDescriptorWriter, writeNonSymmetric) {
	// Private helper: throws when the chain count does not fit (exercised through writeTo)
	auto context = layeredContext();
	context.structure.templates[0].frameDiffs = {1};
	context.descriptor.dependencyTemplate = context.structure.templates[0];
	context.descriptor.activeDecodeTargetsBitmask.reset();
	DependencyDescriptorWriter writer(context);
	// Buffer ends right before the chain count: 24 + 5 + 11 + 4 + 8 + 12 bits = 64 bits
	binary buffer(9);
	CHECK_THROWS_AS(writer.writeTo(buffer.data(), 8), std::logic_error);
	binary full(writer.getSize() + 1);
	CHECK_NOTHROW(writer.writeTo(full.data(), full.size() - 1));
}
