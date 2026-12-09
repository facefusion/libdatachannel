/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtppacketizationconfig.hpp"

#if RTC_ENABLE_MEDIA

using namespace rtc;

TEST(RtpPacketizationConfig, constructor) {
	RtpPacketizationConfig config(0xDEADBEEF, "my-cname", 96, 90000, 3);
	CHECK_EQ(config.ssrc, uint32_t(0xDEADBEEF));
	CHECK_EQ(config.cname, string("my-cname"));
	CHECK_EQ(config.payloadType, uint8_t(96));
	CHECK_EQ(config.clockRate, uint32_t(90000));
	CHECK_EQ(config.videoOrientationId, uint8_t(3));
	CHECK_EQ(config.timestamp, config.startTimestamp);
	CHECK_EQ(config.videoOrientation, uint8_t(0));
	CHECK(!config.mid.has_value());
	CHECK(!config.rid.has_value());
	CHECK(!config.dependencyDescriptorContext.has_value());
	CHECK_EQ(config.playoutDelayId, uint8_t(0));
	CHECK_EQ(config.colorSpaceId, uint8_t(0));
	CHECK_EQ(config.colorRange, uint8_t(2));
	CHECK_EQ(config.absCaptureTimeId, uint8_t(0));
}

TEST(RtpPacketizationConfig, constructor_randomInitialValues) {
	// RFC 3550: initial sequence number and timestamp should be random
	bool sequenceDiffers = false, timestampDiffers = false;
	RtpPacketizationConfig first(1, "c", 96, 90000);
	for (int i = 0; i < 8 && !(sequenceDiffers && timestampDiffers); ++i) {
		RtpPacketizationConfig other(1, "c", 96, 90000);
		sequenceDiffers |= other.sequenceNumber != first.sequenceNumber;
		timestampDiffers |= other.startTimestamp != first.startTimestamp;
	}
	CHECK(sequenceDiffers);
	CHECK(timestampDiffers);
}

TEST(RtpPacketizationConfig, getSecondsFromTimestamp) {
	CHECK_EQ(RtpPacketizationConfig::getSecondsFromTimestamp(90000, 90000), 1.0);
	CHECK_EQ(RtpPacketizationConfig::getSecondsFromTimestamp(0, 48000), 0.0);
	CHECK_EQ(RtpPacketizationConfig::getSecondsFromTimestamp(24000, 48000), 0.5);
	CHECK_EQ(RtpPacketizationConfig::getSecondsFromTimestamp(0xFFFFFFFF, 1), double(0xFFFFFFFF));
}

TEST(RtpPacketizationConfig, timestampToSeconds) {
	RtpPacketizationConfig config(1, "c", 111, 48000);
	CHECK_EQ(config.timestampToSeconds(96000), 2.0);
	CHECK_EQ(config.timestampToSeconds(12), 0.00025);
}

TEST(RtpPacketizationConfig, getTimestampFromSeconds) {
	CHECK_EQ(RtpPacketizationConfig::getTimestampFromSeconds(1.0, 90000), uint32_t(90000));
	CHECK_EQ(RtpPacketizationConfig::getTimestampFromSeconds(0.0, 90000), uint32_t(0));
	// Rounded to nearest
	CHECK_EQ(RtpPacketizationConfig::getTimestampFromSeconds(1.0 / 3.0, 8000), uint32_t(2667));
	// Wraps modulo 2^32
	CHECK_EQ(RtpPacketizationConfig::getTimestampFromSeconds(50000.0, 90000),
	         uint32_t(uint64_t(50000) * 90000 % (uint64_t(1) << 32)));
	// Negative values wrap as well
	CHECK_EQ(RtpPacketizationConfig::getTimestampFromSeconds(-1.0, 90000),
	         uint32_t(0xFFFFFFFF - 90000 + 1));
}

TEST(RtpPacketizationConfig, secondsToTimestamp) {
	RtpPacketizationConfig config(1, "c", 111, 48000);
	CHECK_EQ(config.secondsToTimestamp(0.02), uint32_t(960));
	// Round trip
	CHECK_EQ(config.secondsToTimestamp(config.timestampToSeconds(123456789)), uint32_t(123456789));
}

#endif
