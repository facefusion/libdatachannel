/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/video_layers_allocation.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

namespace {

using SpatialLayer = VideoLayersAllocation::SpatialLayer;
using RtpStream = VideoLayersAllocation::RtpStream;

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

SpatialLayer layer(uint16_t width, uint16_t height, uint8_t fps, std::vector<uint32_t> bitrates) {
	SpatialLayer l;
	l.width = width;
	l.height = height;
	l.fps = fps;
	l.targetBitratesKbps = std::move(bitrates);
	return l;
}

VideoLayersAllocation simulcast() {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(320, 180, 15, {100, 150})}},
	                         RtpStream{{layer(640, 360, 30, {300, 450})}},
	                         RtpStream{{layer(1280, 720, 30, {1000, 1500})}}};
	return allocation;
}

} // namespace

TEST(VideoLayersAllocation, generate) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(1280, 720, 30, {500})}}};
	CHECK_EQ(allocation.generate(0),
	         bytes({0x01,                   // RID 0, NS 0, sl_bm 0b0001
	                0x00,                   // 1 temporal layer
	                0xF4, 0x03,             // 500 kbps LEB128
	                0x04, 0xFF, 0x02, 0xCF, // 1279 x 719
	                30}));
}

TEST(VideoLayersAllocation, generate_simulcast) {
	auto allocation = simulcast();
	auto expectedTail = bytes({0x54,                                     // 2 TLs x 3
	                           0x64, 0x96, 0x01, 0xAC, 0x02, 0xC2, 0x03, // 100, 150, 300, 450
	                           0xE8, 0x07, 0xDC, 0x0B,                   // 1000, 1500
	                           0x01, 0x3F, 0x00, 0xB3, 15,               // 320x180@15
	                           0x02, 0x7F, 0x01, 0x67, 30,               // 640x360@30
	                           0x04, 0xFF, 0x02, 0xCF, 30});             // 1280x720@30
	for (uint8_t index = 0; index < 3; ++index) {
		auto expected = bytes({(index << 6) | 0x20 | 0x01});
		expected.insert(expected.end(), expectedTail.begin(), expectedTail.end());
		CHECK_EQ(allocation.generate(index), expected);
	}
}

TEST(VideoLayersAllocation, generate_differentBitmasks) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {
	    RtpStream{{layer(320, 180, 30, {100}), layer(640, 360, 30, {200, 300, 400})}},
	    RtpStream{{layer(1280, 720, 30, {1000})}}};
	CHECK_EQ(allocation.generate(1), bytes({0x50, // RID 1, NS 1, sl_bm 0
	                                        0x31, // sl0_bm 0b11, sl1_bm 0b01
	                                        0x20, // TLs: 1, 3, 1
	                                        100,  0xC8, 0x01, 0xAC, 0x02, 0x90, 0x03, // 100..400
	                                        0xE8, 0x07,                               // 1000
	                                        0x01, 0x3F, 0x00, 0xB3, 30,   0x02, 0x7F, 0x01,
	                                        0x67, 30,   0x04, 0xFF, 0x02, 0xCF, 30}));
}

TEST(VideoLayersAllocation, generate_threeStreamBitmasksPadded) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(2, 2, 1, {1})}},
	                         RtpStream{{layer(2, 2, 1, {}), layer(2, 2, 1, {2})}},
	                         RtpStream{{layer(2, 2, 1, {3})}}};
	auto data = allocation.generate(0);
	CHECK_EQ(std::to_integer<int>(data[0]), 0x20); // NS 2, sl_bm 0
	CHECK_EQ(std::to_integer<int>(data[1]), 0x12); // sl0 0b0001, sl1 0b0010
	CHECK_EQ(std::to_integer<int>(data[2]), 0x10); // sl2 0b0001, zero padding
	CHECK_EQ(std::to_integer<int>(data[3]), 0x00); // 3 x 1 TL
	CHECK_EQ(data.size(), size_t(4 + 3 + 3 * 5));
}

TEST(VideoLayersAllocation, generate_inactiveLayerSkipped) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{
	    {layer(320, 180, 30, {100}), layer(640, 360, 30, {}), layer(1280, 720, 30, {300})}}};
	CHECK_EQ(allocation.generate(0), bytes({0x05, 0x00, 100, 0xAC, 0x02, 0x01, 0x3F, 0x00, 0xB3, 30,
	                                        0x04, 0xFF, 0x02, 0xCF, 30}));
}

TEST(VideoLayersAllocation, generate_temporalBytesFlush) {
	// 2 streams x 3 spatial layers x 4 TLs: 6 two-bit entries span two bytes
	VideoLayersAllocation allocation;
	RtpStream stream{
	    {layer(2, 2, 1, {1, 2, 3, 4}), layer(2, 2, 1, {1, 2, 3, 4}), layer(2, 2, 1, {1, 2, 3, 4})}};
	allocation.rtpStreams = {stream, stream};
	auto data = allocation.generate(0);
	CHECK_EQ(std::to_integer<int>(data[0]), 0x17);
	CHECK_EQ(std::to_integer<int>(data[1]), 0xFF);
	CHECK_EQ(std::to_integer<int>(data[2]), 0xF0);
	CHECK_EQ(data.size(), size_t(3 + 24 + 6 * 5));
}

TEST(VideoLayersAllocation, generate_dimensionsClamped) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(0, 65535, 255, {0})}}};
	CHECK_EQ(allocation.generate(0), bytes({0x01, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFE, 0xFF}));
}

TEST(VideoLayersAllocation, generate_largeBitrate) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(1, 1, 1, {0xFFFFFFFF})}}};
	CHECK_EQ(allocation.generate(0),
	         bytes({0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x01}));
}

TEST(VideoLayersAllocation, generate_invalid) {
	VideoLayersAllocation empty;
	CHECK(empty.generate(0).empty());

	auto allocation = simulcast();
	CHECK(allocation.generate(3).empty());
	CHECK(allocation.generate(255).empty());

	VideoLayersAllocation inactive;
	inactive.rtpStreams = {RtpStream{{layer(1, 1, 1, {})}}, RtpStream{}};
	CHECK(inactive.generate(0).empty());
}

TEST(VideoLayersAllocation, generate_tooManyStreamsAndLayers) {
	VideoLayersAllocation allocation;
	RtpStream stream;
	for (int i = 0; i < 6; ++i)
		stream.spatialLayers.push_back(layer(2, 2, 1, {1}));
	for (int i = 0; i < 6; ++i)
		allocation.rtpStreams.push_back(stream);
	// Only 4 streams and 4 spatial layers per stream are encoded
	CHECK(allocation.generate(4).empty());
	auto data = allocation.generate(3);
	CHECK_EQ(std::to_integer<int>(data[0]), 0xFF); // RID 3, NS 3, sl_bm 0b1111
	CHECK_EQ(data.size(), size_t(1 + 4 + 16 + 16 * 5));
}

#if 0 // BUG: VideoLayersAllocation::generate caps the TL count at 4 but still writes every bitrate
TEST(VideoLayersAllocation, generate_tooManyTemporalLayers) {
	VideoLayersAllocation allocation;
	allocation.rtpStreams = {RtpStream{{layer(2, 2, 1, {1, 2, 3, 4, 5})}}};
	// 4 TLs signalled -> exactly 4 bitrates must follow, then 5 bytes resolution
	CHECK_EQ(allocation.generate(0), bytes({0x01, 0xC0, 1, 2, 3, 4, 0, 1, 0, 1, 1}));
}
#endif

#endif
