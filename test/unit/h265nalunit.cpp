/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/h265nalunit.hpp"

#if RTC_ENABLE_MEDIA

#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

using namespace rtc;

namespace {

binary bytes(std::initializer_list<int> values) {
	binary result;
	for (int v : values)
		result.push_back(byte(v));
	return result;
}

// type=19 (IDR_W_RADL), layer 0, TID+1 = 1, payload 1..payloadSize
H265NalUnit idrNalu(size_t payloadSize) {
	binary data{byte(0x26), byte(0x01)};
	for (size_t i = 0; i < payloadSize; ++i)
		data.push_back(byte(uint8_t(i + 1)));
	return H265NalUnit(std::move(data));
}

void checkFragments(const H265NalUnit &nalu, const std::vector<H265NalUnitFragment> &fragments,
                    size_t maxFragmentSize) {
	CHECK_GE(fragments.size(), size_t(2));
	binary reassembled(nalu.begin(), nalu.begin() + 2);
	for (size_t i = 0; i < fragments.size(); ++i) {
		const auto &fragment = fragments[i];
		CHECK_LE(fragment.size(), maxFragmentSize);
		CHECK_GT(fragment.size(), size_t(3));
		// PayloadHdr: type 49, F / LayerId / TID copied from the original
		CHECK_EQ(std::to_integer<int>(fragment[0]),
		         (std::to_integer<int>(nalu[0]) & 0x81) | (49 << 1));
		CHECK_EQ(fragment[1], nalu[1]);
		CHECK_EQ(int(fragment.unitType()), int(nalu.unitType()));
		auto expected = i == 0                      ? H265NalUnitFragment::FragmentType::Start
		                : i + 1 == fragments.size() ? H265NalUnitFragment::FragmentType::End
		                                            : H265NalUnitFragment::FragmentType::Middle;
		CHECK(fragment.type() == expected);
		auto payload = fragment.payload();
		reassembled.insert(reassembled.end(), payload.begin(), payload.end());
	}
	CHECK_EQ(reassembled, binary(nalu));
}

} // namespace

// Header accessors (inline, exercised for the bit layout)

TEST(H265NalUnit, headerBitFields) {
	H265NalUnit nalu(bytes({0xA7, 0xFF, 0x42})); // F=1 type=19 layer=63 TID+1=7
	CHECK(nalu.forbiddenBit());
	CHECK_EQ(int(nalu.unitType()), 19);
	CHECK_EQ(int(nalu.nuhLayerId()), 63);
	CHECK_EQ(int(nalu.nuhTempIdPlus1()), 7);
	CHECK_EQ(nalu.payload(), bytes({0x42}));

	H265NalUnit empty;
	CHECK_EQ(empty.size(), size_t(2));
	empty.setForbiddenBit(true);
	empty.setUnitType(0xFF);
	CHECK_EQ(binary(empty), bytes({0xFE, 0x00}));
	empty.setUnitType(32);
	empty.setNuhLayerId(0x21);
	empty.setNuhTempIdPlus1(0xFA);
	CHECK_EQ(binary(empty), bytes({0xC1, 0x0A}));
	CHECK_EQ(int(empty.nuhLayerId()), 0x21);
	CHECK_EQ(int(empty.nuhTempIdPlus1()), 2);
	empty.setPayload(bytes({5, 6}));
	CHECK_EQ(binary(empty), bytes({0xC1, 0x0A, 5, 6}));
}

// H265NalUnit::GenerateFragments

TEST(H265NalUnit, GenerateFragments) {
	std::vector<H265NalUnit> nalus = {idrNalu(4), idrNalu(8), H265NalUnit(bytes({0x02, 0x01}))};
	auto result = H265NalUnit::GenerateFragments(nalus, 6);
	CHECK_EQ(result.size(), size_t(1 + 4 + 1));
	CHECK_EQ(result[0], binary(nalus[0]));
	CHECK_EQ(result[1], bytes({0x62, 0x01, 0x93, 1, 2}));
	CHECK_EQ(result[2], bytes({0x62, 0x01, 0x13, 3, 4}));
	CHECK_EQ(result[4], bytes({0x62, 0x01, 0x53, 7, 8}));
	CHECK_EQ(result[5], bytes({0x02, 0x01}));
}

TEST(H265NalUnit, GenerateFragments_empty) {
	CHECK(H265NalUnit::GenerateFragments({}, 1200).empty());
}

// H265NalUnit::generateFragments

TEST(H265NalUnit, generateFragments) {
	auto nalu = idrNalu(8);
	auto fragments = nalu.generateFragments(6);
	CHECK_EQ(fragments.size(), size_t(4));
	CHECK_EQ(binary(fragments[0]), bytes({0x62, 0x01, 0x93, 1, 2}));
	CHECK_EQ(binary(fragments[1]), bytes({0x62, 0x01, 0x13, 3, 4}));
	CHECK_EQ(binary(fragments[2]), bytes({0x62, 0x01, 0x13, 5, 6}));
	CHECK_EQ(binary(fragments[3]), bytes({0x62, 0x01, 0x53, 7, 8}));
	checkFragments(nalu, fragments, 6);
}

TEST(H265NalUnit, generateFragments_keepsLayerAndTid) {
	binary data = bytes({0xA7, 0xFF});
	for (int i = 0; i < 20; ++i)
		data.push_back(byte(i));
	H265NalUnit nalu(std::move(data));
	auto fragments = nalu.generateFragments(10);
	CHECK_EQ(std::to_integer<int>(fragments[0][0]), 0xE3);
	CHECK_EQ(std::to_integer<int>(fragments[0][1]), 0xFF);
	CHECK_EQ(int(fragments[0].nuhLayerId()), 63);
	CHECK_EQ(int(fragments[0].nuhTempIdPlus1()), 7);
	CHECK(fragments[0].forbiddenBit());
	checkFragments(nalu, fragments, 10);
}

TEST(H265NalUnit, generateFragments_manySizes) {
	for (size_t payloadSize : {5, 6, 17, 100, 1198, 1199, 5000, 100000}) {
		auto nalu = idrNalu(payloadSize);
		for (size_t maxSize : {6, 7, 8, 64, 1200}) {
			if (nalu.size() <= maxSize)
				continue;
			checkFragments(nalu, nalu.generateFragments(maxSize), maxSize);
		}
	}
}

#if 0 // BUG: H265NalUnit::generateFragments with maxFragmentSize <= 5 loops forever (0-byte step)
      // or underflows size_t
TEST(H265NalUnit, generateFragments_tinyMaxSize) {
	// maxFragmentSize 5 with 6-byte unit: ceil(6 / 2) - 3 == 0 -> offset never advances
	CHECK_THROWS(idrNalu(4).generateFragments(5));
	// maxFragmentSize 2: ceil(10 / 5) - 3 wraps to SIZE_MAX -> iterator range far past the payload
	CHECK_THROWS(idrNalu(8).generateFragments(2));
}
#endif

// H265NalUnitFragment

TEST(H265NalUnitFragment, constructor) {
	H265NalUnitFragment fragment(H265NalUnitFragment::FragmentType::Start, true, 0x21, 3, 19,
	                             bytes({7, 8}));
	CHECK_EQ(binary(fragment), bytes({0xE3, 0x0B, 0x93, 7, 8}));
	CHECK(fragment.forbiddenBit());
	CHECK_EQ(int(fragment.nuhLayerId()), 0x21);
	CHECK_EQ(int(fragment.nuhTempIdPlus1()), 3);
	CHECK_EQ(int(fragment.unitType()), 19);
	CHECK(fragment.type() == H265NalUnitFragment::FragmentType::Start);
	CHECK_EQ(fragment.payload(), bytes({7, 8}));
	fragment.setPayload(bytes({1}));
	CHECK_EQ(binary(fragment), bytes({0xE3, 0x0B, 0x93, 1}));
	fragment.setUnitType(0xFF);
	CHECK_EQ(std::to_integer<int>(fragment[2]), 0xBF);
}

TEST(H265NalUnitFragment, constructor_emptyPayload) {
	H265NalUnitFragment fragment(H265NalUnitFragment::FragmentType::End, false, 0, 1, 1, binary());
	CHECK_EQ(binary(fragment), bytes({0x62, 0x01, 0x41}));
	CHECK(fragment.payload().empty());
}

TEST(H265NalUnitFragment, fragmentsFrom) {
	auto nalu = std::make_shared<H265NalUnit>(idrNalu(8));
	auto fragments = H265NalUnitFragment::fragmentsFrom(nalu, 6);
	CHECK_EQ(fragments.size(), size_t(4));
	CHECK_EQ(binary(*fragments[0]), bytes({0x62, 0x01, 0x93, 1, 2}));
	CHECK(fragments[3]->type() == H265NalUnitFragment::FragmentType::End);
}

TEST(H265NalUnitFragment, setFragmentType) {
	H265NalUnitFragment fragment(H265NalUnitFragment::FragmentType::Middle, false, 0, 1, 19,
	                             bytes({1}));
	CHECK_EQ(std::to_integer<int>(fragment[2]), 0x13);
	CHECK(fragment.type() == H265NalUnitFragment::FragmentType::Middle);
	fragment.setFragmentType(H265NalUnitFragment::FragmentType::Start);
	CHECK_EQ(std::to_integer<int>(fragment[2]), 0x93);
	fragment.setFragmentType(H265NalUnitFragment::FragmentType::End);
	CHECK_EQ(std::to_integer<int>(fragment[2]), 0x53);
	CHECK(fragment.type() == H265NalUnitFragment::FragmentType::End);
	fragment[2] = byte(0xFF);
	fragment.setFragmentType(H265NalUnitFragment::FragmentType::Middle);
	CHECK_EQ(std::to_integer<int>(fragment[2]), 0x3F);
}

// H265NalUnits

TEST(H265NalUnits, generateFragments) {
	H265NalUnits nalus;
	nalus.push_back(std::make_shared<H265NalUnit>(idrNalu(4)));
	nalus.push_back(std::make_shared<H265NalUnit>(idrNalu(8)));
	auto result = nalus.generateFragments(6);
	CHECK_EQ(result.size(), size_t(5));
	CHECK_EQ(*result[0], binary(idrNalu(4)));
	CHECK_EQ(*result[1], bytes({0x62, 0x01, 0x93, 1, 2}));
	CHECK_EQ(*result[4], bytes({0x62, 0x01, 0x53, 7, 8}));
	CHECK(H265NalUnits().generateFragments(H265NalUnits::defaultMaximumFragmentSize).empty());
}

#endif
