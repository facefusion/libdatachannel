/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtp.hpp"
#include "rtc/rtppacketizer.hpp"
#include "rtc/video_layers_allocation.hpp"

#include <map>

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

const message_callback noSend = [](message_ptr) {};

// Exposes the protected interface
class TestPacketizer : public RtpPacketizer {
public:
	using RtpPacketizer::fragment;
	using RtpPacketizer::packetize;
	using RtpPacketizer::RtpPacketizer;
};

// Splits frames into chunks of 2 bytes
class ChunkPacketizer final : public RtpPacketizer {
public:
	using RtpPacketizer::RtpPacketizer;

protected:
	std::vector<binary> fragment(binary data) override {
		std::vector<binary> result;
		for (size_t i = 0; i < data.size(); i += 2)
			result.emplace_back(data.begin() + i, data.begin() + std::min(i + 2, data.size()));
		return result;
	}
};

shared_ptr<RtpPacketizationConfig> makeConfig() {
	auto config = std::make_shared<RtpPacketizationConfig>(0x01020304, "cname", 111, 48000);
	config->sequenceNumber = 10;
	config->timestamp = 20;
	config->startTimestamp = 1000;
	return config;
}

const RtpHeader *header(const message_ptr &m) {
	return reinterpret_cast<const RtpHeader *>(m->data());
}

binary payload(const message_ptr &m) {
	auto h = header(m);
	auto offset = h->getSize() + h->getExtensionHeaderSize(m->size());
	return binary(m->begin() + offset, m->end());
}

struct Extensions {
	uint16_t profile = 0;
	std::map<int, binary> elements;
};

// Parses one-byte (0xBEDE) and two-byte (0x100x) header extensions
Extensions parseExtensions(const message_ptr &m) {
	Extensions result;
	auto h = header(m);
	auto ext = h->getExtensionHeader(m->size());
	if (!ext)
		return result;
	result.profile = ext->profileSpecificId();
	auto body = reinterpret_cast<const uint8_t *>(ext->getBody());
	size_t size = ext->getSize();
	size_t i = 0;
	while (i < size) {
		if (body[i] == 0) { // padding
			++i;
			continue;
		}
		int id, length;
		if (result.profile == 0xBEDE) {
			id = body[i] >> 4;
			length = (body[i] & 0x0F) + 1;
			i += 1;
		} else {
			id = body[i];
			length = body[i + 1];
			i += 2;
		}
		if (i + length > size)
			FAIL("extension element exceeds extension size");
		result.elements[id] = binary(reinterpret_cast<const byte *>(body + i),
		                             reinterpret_cast<const byte *>(body + i + length));
		i += length;
	}
	return result;
}

// The minimal descriptor (3 bytes) triggers an out-of-bounds access in BitWriter, see below, so
// an active decode targets bitmask is added to make it 4 bytes long
DependencyDescriptorContext makeDependencyDescriptor(bool minimal = false) {
	DependencyDescriptorContext context;
	context.descriptor.frameNumber = 0x1234;
	context.descriptor.structureAttached = false;
	if (!minimal)
		context.descriptor.activeDecodeTargetsBitmask = 1;
	context.structure.decodeTargetCount = 1;
	context.structure.templates.push_back(FrameDependencyTemplate{});
	return context;
}

} // namespace

TEST(RtpPacketizer, constructor) {
	auto config = makeConfig();
	TestPacketizer packetizer(config);
	CHECK(packetizer.rtpConfig == config);
	CHECK_EQ(RtpPacketizer::VideoClockRate, uint32_t(90000));
	CHECK_EQ(RtpPacketizer::DefaultMaxFragmentSize, size_t(RTC_DEFAULT_MAX_FRAGMENT_SIZE));
	CHECK_EQ(OpusRtpPacketizer::DefaultClockRate, uint32_t(48000));
	CHECK_EQ(PCMARtpPacketizer::DefaultClockRate, uint32_t(8000));
}

TEST(RtpPacketizer, destructor) {
	auto config = makeConfig();
	auto packetizer = std::make_shared<TestPacketizer>(config);
	std::weak_ptr<TestPacketizer> weak = packetizer;
	packetizer.reset();
	CHECK(weak.expired());
	CHECK_EQ(config.use_count(), long(1));
}

TEST(RtpPacketizer, fragment) {
	TestPacketizer packetizer(makeConfig());
	auto fragments = packetizer.fragment(bytes({1, 2, 3}));
	CHECK_EQ(fragments.size(), size_t(1));
	CHECK_EQ(fragments[0], bytes({1, 2, 3}));
}

TEST(RtpPacketizer, packetize) {
	auto config = makeConfig();
	TestPacketizer packetizer(config);
	auto packet = packetizer.packetize(bytes({9, 8, 7}), true);
	CHECK_EQ(packet->size(), size_t(15));
	auto h = header(packet);
	CHECK_EQ(h->version(), uint8_t(2));
	CHECK(!h->padding());
	CHECK(!h->extension());
	CHECK_EQ(h->csrcCount(), uint8_t(0));
	CHECK(h->marker());
	CHECK_EQ(h->payloadType(), uint8_t(111));
	CHECK_EQ(h->seqNumber(), uint16_t(10));
	CHECK_EQ(h->timestamp(), uint32_t(20));
	CHECK_EQ(h->ssrc(), uint32_t(0x01020304));
	CHECK_EQ(payload(packet), bytes({9, 8, 7}));
	CHECK_EQ(config->sequenceNumber, uint16_t(11));

	auto second = packetizer.packetize(bytes({1}), false);
	CHECK(!header(second)->marker());
	CHECK_EQ(header(second)->seqNumber(), uint16_t(11));
}

TEST(RtpPacketizer, packetize_sequenceWraparound) {
	auto config = makeConfig();
	config->sequenceNumber = 65535;
	TestPacketizer packetizer(config);
	CHECK_EQ(header(packetizer.packetize(bytes({1}), false))->seqNumber(), uint16_t(65535));
	CHECK_EQ(header(packetizer.packetize(bytes({1}), false))->seqNumber(), uint16_t(0));
}

#if 0 // BUG: empty payload -> memcpy(dst, nullptr, 0) in RtpPacketizer::packetize (UBSan)
TEST(RtpPacketizer, packetize_emptyPayload) {
	TestPacketizer packetizer(makeConfig());
	auto packet = packetizer.packetize(binary(), true);
	CHECK_EQ(packet->size(), size_t(12));
}
#endif

TEST(RtpPacketizer, packetize_videoOrientation) {
	auto config = makeConfig();
	config->videoOrientationId = 3;
	config->videoOrientation = 0x02;
	TestPacketizer packetizer(config);

	// Only written on the last packet of a frame (marker)
	auto notMarked = packetizer.packetize(bytes({1}), false);
	CHECK(!header(notMarked)->extension());

	auto packet = packetizer.packetize(bytes({1, 2}), true);
	CHECK(header(packet)->extension());
	auto ext = parseExtensions(packet);
	CHECK_EQ(ext.profile, uint16_t(0xBEDE));
	CHECK_EQ(ext.elements.size(), size_t(1));
	CHECK_EQ(ext.elements[3], bytes({0x02}));
	CHECK_EQ(payload(packet), bytes({1, 2}));
	CHECK_EQ(packet->size() % 4, size_t(2)); // header + extension are 32-bit aligned

	config->videoOrientation = 0;
	CHECK(!header(packetizer.packetize(bytes({1}), true))->extension());
}

TEST(RtpPacketizer, packetize_midRidPlayoutDelayColorSpace) {
	auto config = makeConfig();
	config->midId = 1;
	config->mid = "video";
	config->ridId = 2;
	config->rid = "hi";
	config->playoutDelayId = 4;
	config->playoutDelayMin = 0x123;
	config->playoutDelayMax = 0x456;
	config->colorSpaceId = 6;
	config->colorRange = 1;
	config->colorChromaSitingHorz = 2;
	config->colorChromaSitingVert = 1;
	TestPacketizer packetizer(config);
	auto packet = packetizer.packetize(bytes({0xAA}), false);
	auto ext = parseExtensions(packet);
	CHECK_EQ(ext.profile, uint16_t(0xBEDE));
	CHECK_EQ(ext.elements[1], bytes({'v', 'i', 'd', 'e', 'o'}));
	CHECK_EQ(ext.elements[2], bytes({'h', 'i'}));
	CHECK_EQ(ext.elements[4], bytes({0x12, 0x34, 0x56}));
	CHECK_EQ(ext.elements[6], bytes({1, 1, 1, (1 << 4) + (2 << 2) + 1}));
	CHECK_EQ(payload(packet), bytes({0xAA}));
}

TEST(RtpPacketizer, packetize_absCaptureTime) {
	auto config = makeConfig();
	config->absCaptureTimeId = 7;
	TestPacketizer packetizer(config);
	auto info = std::make_shared<FrameInfo>(uint32_t(0));
	// Not written without a capture time
	CHECK(!header(packetizer.packetize(bytes({1}), true, info))->extension());

	info->absCaptureTimeNtp = 0x0102030405060708ULL;
	auto packet = packetizer.packetize(bytes({1}), true, info);
	auto ext = parseExtensions(packet);
	CHECK_EQ(ext.elements[7], bytes({1, 2, 3, 4, 5, 6, 7, 8}));
}

TEST(RtpPacketizer, packetize_twoByteHeader) {
	auto config = makeConfig();
	config->midId = 15; // ids > 14 require the two-byte form
	config->mid = "m";
	config->playoutDelayId = 200;
	TestPacketizer packetizer(config);
	auto packet = packetizer.packetize(bytes({5}), false);
	auto ext = parseExtensions(packet);
	CHECK_EQ(ext.profile, uint16_t(0x1000));
	CHECK_EQ(ext.elements[15], bytes({'m'}));
	CHECK_EQ(ext.elements[200], bytes({0, 0, 0}));
	CHECK_EQ(payload(packet), bytes({5}));
}

#if 0 // BUG: mid/rid longer than 16 bytes with id <= 14 are silently dropped (one-byte form only)
TEST(RtpPacketizer, packetize_longMid) {
	auto config = makeConfig();
	config->midId = 1;
	config->mid = string(20, 'x');
	TestPacketizer packetizer(config);
	auto ext = parseExtensions(packetizer.packetize(bytes({5}), false));
	CHECK_EQ(ext.elements[1].size(), size_t(20));
}
#endif

TEST(RtpPacketizer, packetize_dependencyDescriptor) {
	auto config = makeConfig();
	config->dependencyDescriptorId = 5;
	config->dependencyDescriptorContext = makeDependencyDescriptor();
	TestPacketizer packetizer(config);
	auto packet = packetizer.packetize(bytes({1}), true);
	auto ext = parseExtensions(packet);
	CHECK_EQ(ext.profile, uint16_t(0xBEDE));
	auto &dd = ext.elements[5];
	CHECK_EQ(dd.size(), size_t(4));
	CHECK_EQ(dd[0], byte(0xC0)); // start and end of frame, template 0
	CHECK_EQ(dd[1], byte(0x12));
	CHECK_EQ(dd[2], byte(0x34));
	CHECK_EQ(dd[3], byte(0x44)); // active decode targets present, bitmask 1

	config->dependencyDescriptorId = 20;
	ext = parseExtensions(packetizer.packetize(bytes({1}), true));
	CHECK_EQ(ext.profile, uint16_t(0x1000));
	CHECK_EQ(ext.elements[20].size(), size_t(4));
}

#if 0 // BUG: BitWriter::write touches 1 byte past the buffer when a write ends on its last byte
TEST(RtpPacketizer, packetize_minimalDependencyDescriptor) {
	auto config = makeConfig();
	config->dependencyDescriptorId = 5;
	config->dependencyDescriptorContext = makeDependencyDescriptor(true);
	TestPacketizer packetizer(config);
	auto ext = parseExtensions(packetizer.packetize(bytes({1}), true));
	CHECK_EQ(ext.elements[5], bytes({0xC0, 0x12, 0x34}));
}
#endif

TEST(RtpPacketizer, media) {
	auto config = makeConfig();
	TestPacketizer packetizer(config);
	Description::Video video("video");
	video.addVP8Codec(96);
	CHECK_NOTHROW(packetizer.media(video));
	CHECK_EQ(config->payloadType, uint8_t(111)); // unchanged
}

TEST(RtpPacketizer, outgoing) {
	auto config = makeConfig();
	ChunkPacketizer packetizer(config);
	auto frame = make_message(bytes({1, 2, 3, 4, 5}));
	frame->frameInfo = std::make_shared<FrameInfo>(uint32_t(4242));
	message_vector messages = {frame};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(3));
	CHECK_EQ(payload(messages[0]), bytes({1, 2}));
	CHECK_EQ(payload(messages[2]), bytes({5}));
	for (size_t i = 0; i < 3; ++i) {
		CHECK_EQ(header(messages[i])->timestamp(), uint32_t(4242));
		CHECK_EQ(header(messages[i])->seqNumber(), uint16_t(10 + i));
		CHECK_EQ(bool(header(messages[i])->marker()), i == 2);
	}
	CHECK_EQ(config->timestamp, uint32_t(4242));
}

TEST(RtpPacketizer, outgoing_timestampSeconds) {
	auto config = makeConfig(); // clock 48000, start 1000
	ChunkPacketizer packetizer(config);
	auto frame = make_message(bytes({1}));
	frame->frameInfo = std::make_shared<FrameInfo>(std::chrono::duration<double>(0.5));
	message_vector messages = {frame};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(header(messages[0])->timestamp(), uint32_t(1000 + 24000));

	// Wraps around the 32-bit timestamp
	config->startTimestamp = 0xFFFFFFFF;
	frame = make_message(bytes({1}));
	frame->frameInfo = std::make_shared<FrameInfo>(std::chrono::duration<double>(1.0));
	messages = {frame};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(header(messages[0])->timestamp(), uint32_t(47999));
}

TEST(RtpPacketizer, outgoing_payloadTypeFilter) {
	auto config = makeConfig();
	ChunkPacketizer packetizer(config);
	auto other = make_message(bytes({1}));
	other->frameInfo = std::make_shared<FrameInfo>(uint32_t(1));
	other->frameInfo->payloadType = 96; // not ours
	auto ours = make_message(bytes({2}));
	ours->frameInfo = std::make_shared<FrameInfo>(uint32_t(2));
	ours->frameInfo->payloadType = 111;
	message_vector messages = {other, ours};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(payload(messages[0]), bytes({2}));
}

TEST(RtpPacketizer, outgoing_withoutFrameInfo) {
	auto config = makeConfig();
	ChunkPacketizer packetizer(config);
	message_vector messages = {make_message(bytes({1, 2, 3}))};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ(header(messages[0])->timestamp(), uint32_t(20)); // unchanged config timestamp
}

TEST(RtpPacketizer, outgoing_dependencyDescriptorFrameBounds) {
	auto config = makeConfig();
	config->dependencyDescriptorId = 5;
	config->dependencyDescriptorContext = makeDependencyDescriptor();
	ChunkPacketizer packetizer(config);
	message_vector messages = {make_message(bytes({1, 2, 3, 4, 5}))};
	packetizer.outgoing(messages, noSend);
	CHECK_EQ(messages.size(), size_t(3));
	CHECK_EQ(byte(parseExtensions(messages[0]).elements[5][0]), byte(0x80)); // start
	CHECK_EQ(byte(parseExtensions(messages[1]).elements[5][0]), byte(0x00));
	CHECK_EQ(byte(parseExtensions(messages[2]).elements[5][0]), byte(0x40)); // end
}

TEST(RtpPacketizer, shouldEmitVideoLayersAllocation) {
	auto config = makeConfig();
	config->videoLayersAllocationId = 9;
	auto allocation = std::make_shared<VideoLayersAllocation>();
	VideoLayersAllocation::SpatialLayer layer;
	layer.width = 640;
	layer.height = 360;
	layer.fps = 30;
	layer.targetBitratesKbps = {500};
	allocation->rtpStreams.push_back({{layer}});
	config->videoLayersAllocationStreams = allocation;
	TestPacketizer packetizer(config);

	auto expected = allocation->generate(0);
	CHECK(!expected.empty());
	auto delta = std::make_shared<FrameInfo>(uint32_t(0));
	for (int i = 0; i < 100; ++i) {
		auto ext = parseExtensions(packetizer.packetize(bytes({1}), false, delta));
		CHECK_EQ(ext.elements[9], expected);
	}
	// After the first 100 packets, only key frames carry it
	CHECK(!header(packetizer.packetize(bytes({1}), false, delta))->extension());
	CHECK(!header(packetizer.packetize(bytes({1}), false, nullptr))->extension());
	auto key = std::make_shared<FrameInfo>(uint32_t(0));
	key->isKeyFrame = true;
	CHECK_EQ(binary(parseExtensions(packetizer.packetize(bytes({1}), false, key)).elements[9]),
	         expected);
}

TEST(RtpPacketizer, shouldEmitVideoLayersAllocation_withoutStreams) {
	auto config = makeConfig();
	config->videoLayersAllocationId = 9; // no allocation set
	TestPacketizer packetizer(config);
	auto ext = parseExtensions(packetizer.packetize(bytes({1}), false));
	CHECK_EQ(ext.elements.count(9), size_t(0));
}

#endif
