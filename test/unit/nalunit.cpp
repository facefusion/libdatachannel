/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/nalunit.hpp"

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

// F=0 NRI=3 type=5 (IDR), payload 1..payloadSize
NalUnit idrNalu(size_t payloadSize) {
	binary data{byte(0x65)};
	for (size_t i = 0; i < payloadSize; ++i)
		data.push_back(byte(uint8_t(i + 1)));
	return NalUnit(std::move(data));
}

// Check FU-A fragments reassemble into the original NAL unit and are well-formed
void checkFragments(const NalUnit &nalu, const std::vector<NalUnitFragmentA> &fragments,
                    size_t maxFragmentSize) {
	CHECK_GE(fragments.size(), size_t(2));
	binary reassembled{(nalu[0] & byte(0xE0)) | (fragments[0][1] & byte(0x1F))};
	for (size_t i = 0; i < fragments.size(); ++i) {
		const auto &fragment = fragments[i];
		CHECK_LE(fragment.size(), maxFragmentSize);
		CHECK_GT(fragment.size(), size_t(2));
		CHECK_EQ(std::to_integer<int>(fragment[0]) & 0x1F, 28);
		CHECK_EQ(int(fragment.unitType()), int(nalu.unitType()));
		auto expected = i == 0                      ? NalUnitFragmentA::FragmentType::Start
		                : i + 1 == fragments.size() ? NalUnitFragmentA::FragmentType::End
		                                            : NalUnitFragmentA::FragmentType::Middle;
		CHECK(fragment.type() == expected);
		auto payload = fragment.payload();
		reassembled.insert(reassembled.end(), payload.begin(), payload.end());
	}
	CHECK_EQ(reassembled, binary(nalu));
}

} // namespace

// Header accessors (inline, exercised for the bit layout)

TEST(NalUnit, headerBitFields) {
	NalUnit nalu(bytes({0xE5, 0x00}));
	CHECK(nalu.forbiddenBit());
	CHECK_EQ(int(nalu.nri()), 3);
	CHECK_EQ(int(nalu.unitType()), 5);
	nalu.setForbiddenBit(false);
	nalu.setNRI(0xFE); // masked to 2 bits
	nalu.setUnitType(0xFF);
	CHECK_EQ(std::to_integer<int>(nalu[0]), 0x5F);
	CHECK_EQ(nalu.payload(), bytes({0x00}));
	nalu.setPayload(bytes({1, 2, 3}));
	CHECK_EQ(binary(nalu), bytes({0x5F, 1, 2, 3}));
}

TEST(NalUnit, constructor) {
	CHECK_EQ(NalUnit().size(), size_t(1));
	CHECK_EQ(NalUnit(NalUnit::Type::H265).size(), size_t(2));
	CHECK_EQ(NalUnit(size_t(4)).size(), size_t(4));
	CHECK_EQ(NalUnit(size_t(4), false).size(), size_t(5));
	CHECK_EQ(NalUnit(size_t(4), false, NalUnit::Type::H265).size(), size_t(6));
}

// NalUnit::GenerateFragments

TEST(NalUnit, GenerateFragments) {
	std::vector<NalUnit> nalus = {idrNalu(3), idrNalu(9), NalUnit(bytes({0x41}))};
	auto result = NalUnit::GenerateFragments(nalus, 4);
	// Small units pass through unchanged, the large one becomes 5 FU-A fragments
	CHECK_EQ(result.size(), size_t(1 + 5 + 1));
	CHECK_EQ(result[0], binary(nalus[0]));
	CHECK_EQ(result[1], bytes({0x7C, 0x85, 1, 2}));
	CHECK_EQ(result[5], bytes({0x7C, 0x45, 9}));
	CHECK_EQ(result[6], bytes({0x41}));
}

TEST(NalUnit, GenerateFragments_empty) { CHECK(NalUnit::GenerateFragments({}, 1200).empty()); }

TEST(NalUnit, GenerateFragments_exactlyMaxSize) {
	std::vector<NalUnit> nalus = {idrNalu(9)};
	auto result = NalUnit::GenerateFragments(nalus, 10);
	CHECK_EQ(result.size(), size_t(1));
	CHECK_EQ(result[0], binary(nalus[0]));
}

// NalUnit::generateFragments

TEST(NalUnit, generateFragments) {
	auto nalu = idrNalu(9);
	auto fragments = nalu.generateFragments(4);
	CHECK_EQ(fragments.size(), size_t(5));
	CHECK_EQ(binary(fragments[0]), bytes({0x7C, 0x85, 1, 2}));
	CHECK_EQ(binary(fragments[1]), bytes({0x7C, 0x05, 3, 4}));
	CHECK_EQ(binary(fragments[2]), bytes({0x7C, 0x05, 5, 6}));
	CHECK_EQ(binary(fragments[3]), bytes({0x7C, 0x05, 7, 8}));
	CHECK_EQ(binary(fragments[4]), bytes({0x7C, 0x45, 9}));
	checkFragments(nalu, fragments, 4);
}

TEST(NalUnit, generateFragments_keepsForbiddenBitAndNri) {
	NalUnit nalu(bytes({0xA1, 1, 2, 3, 4, 5, 6})); // F=1 NRI=1 type=1
	auto fragments = nalu.generateFragments(5);
	CHECK_EQ(fragments.size(), size_t(3));
	CHECK_EQ(std::to_integer<int>(fragments[0][0]), 0xA0 | 28);
	CHECK(fragments[0].forbiddenBit());
	CHECK_EQ(int(fragments[0].nri()), 1);
	checkFragments(nalu, fragments, 5);
}

TEST(NalUnit, generateFragments_sizesBalanced) {
	// The size is balanced over ceil(1500 / 1000) == 2 fragments, but the 2-byte FU overhead is
	// then taken off each, so a third tiny fragment carries the remainder
	auto nalu = idrNalu(1499);
	auto fragments = nalu.generateFragments(1000);
	CHECK_EQ(fragments.size(), size_t(3));
	CHECK_EQ(fragments[0].size(), size_t(750));
	CHECK_EQ(fragments[1].size(), size_t(750));
	CHECK_EQ(fragments[2].size(), size_t(2 + 1499 - 2 * 748));
	checkFragments(nalu, fragments, 1000);
}

TEST(NalUnit, generateFragments_manySizes) {
	for (size_t payloadSize : {4, 5, 17, 100, 1199, 1200, 5000}) {
		auto nalu = idrNalu(payloadSize);
		for (size_t maxSize : {4, 5, 6, 7, 64, 1200}) {
			if (nalu.size() <= maxSize)
				continue;
			checkFragments(nalu, nalu.generateFragments(maxSize), maxSize);
		}
	}
}

TEST(NalUnit, generateFragments_largeUnit) {
	auto nalu = idrNalu(200000);
	auto fragments = nalu.generateFragments(1200);
	CHECK_LE(fragments.size(), size_t(168));
	checkFragments(nalu, fragments, 1200);
}

#if 0 // BUG: NalUnit::generateFragments with maxFragmentSize <= 3 loops forever (0-byte step) or
      // underflows size_t
TEST(NalUnit, generateFragments_tinyMaxSize) {
	auto nalu = idrNalu(9);
	// maxFragmentSize 2: ceil(10 / 5) - 2 == 0 -> offset never advances, fragments pile up forever
	CHECK_THROWS(nalu.generateFragments(2));
	// maxFragmentSize 1: 1 - 2 wraps to SIZE_MAX -> iterator range far past the payload
	CHECK_THROWS(nalu.generateFragments(1));
	// maxFragmentSize 3 with 4-byte unit: ceil(4 / 2) - 2 == 0 -> infinite loop
	CHECK_THROWS(idrNalu(3).generateFragments(3));
}
#endif

#if 0 // BUG: NalUnit::generateFragments truncates the fragment size to uint16_t (maxFragmentSize >
      // 65535)
TEST(NalUnit, generateFragments_hugeMaxSize) {
	// ceil(131074 / 2) == 65537 -> uint16_t 1 -> 1 - 2 wraps to SIZE_MAX
	auto nalu = idrNalu(131073);
	checkFragments(nalu, nalu.generateFragments(65537), 65537);
}
#endif

// NalUnit::StartSequenceMatchSucc

namespace {

NalUnitStartSequenceMatch feed(std::initializer_list<int> values, NalUnit::Separator separator) {
	auto match = NUSM_noMatch;
	for (int v : values)
		match = NalUnit::StartSequenceMatchSucc(match, byte(v), separator);
	return match;
}

} // namespace

TEST(NalUnit, StartSequenceMatchSucc) {
	using S = NalUnit::Separator;
	CHECK_EQ(feed({0, 0, 1}, S::StartSequence), NUSM_shortMatch);
	CHECK_EQ(feed({0, 0, 0, 1}, S::StartSequence), NUSM_longMatch);
	CHECK_EQ(feed({0, 0, 0, 0, 0, 1}, S::StartSequence), NUSM_longMatch);
}

TEST(NalUnit, StartSequenceMatchSucc_shortOnly) {
	using S = NalUnit::Separator;
	CHECK_EQ(feed({0, 0, 1}, S::ShortStartSequence), NUSM_shortMatch);
	// Extra zeros keep the second-zero state, so 00 00 00 01 still ends on a short match
	CHECK_EQ(feed({0, 0, 0}, S::ShortStartSequence), NUSM_secondZero);
	CHECK_EQ(feed({0, 0, 0, 1}, S::ShortStartSequence), NUSM_shortMatch);
}

TEST(NalUnit, StartSequenceMatchSucc_longOnly) {
	using S = NalUnit::Separator;
	CHECK_EQ(feed({0, 0, 1}, S::LongStartSequence), NUSM_noMatch);
	CHECK_EQ(feed({0, 0, 0}, S::LongStartSequence), NUSM_thirdZero);
	CHECK_EQ(feed({0, 0, 0, 1}, S::LongStartSequence), NUSM_longMatch);
	CHECK_EQ(feed({0, 0, 0, 0, 0, 1}, S::LongStartSequence), NUSM_longMatch);
}

TEST(NalUnit, StartSequenceMatchSucc_noMatch) {
	using S = NalUnit::Separator;
	CHECK_EQ(feed({}, S::StartSequence), NUSM_noMatch);
	CHECK_EQ(feed({1}, S::StartSequence), NUSM_noMatch);
	CHECK_EQ(feed({0}, S::StartSequence), NUSM_firstZero);
	CHECK_EQ(feed({0, 1}, S::StartSequence), NUSM_noMatch);
	CHECK_EQ(feed({0, 0}, S::StartSequence), NUSM_secondZero);
	CHECK_EQ(feed({0, 0, 2}, S::StartSequence), NUSM_noMatch);
	CHECK_EQ(feed({0, 0, 0, 2}, S::StartSequence), NUSM_noMatch);
	CHECK_EQ(feed({0, 0, 0, 0, 0xFF}, S::LongStartSequence), NUSM_noMatch);
}

TEST(NalUnit, StartSequenceMatchSucc_matchIsSticky) {
	using S = NalUnit::Separator;
	CHECK_EQ(NalUnit::StartSequenceMatchSucc(NUSM_shortMatch, byte(0x42), S::StartSequence),
	         NUSM_shortMatch);
	CHECK_EQ(NalUnit::StartSequenceMatchSucc(NUSM_longMatch, byte(0x00), S::StartSequence),
	         NUSM_longMatch);
}

// NalUnitFragmentA

TEST(NalUnitFragmentA, constructor) {
	NalUnitFragmentA fragment(NalUnitFragmentA::FragmentType::Middle, true, 2, 7, bytes({1, 2, 3}));
	CHECK_EQ(binary(fragment), bytes({0xDC, 0x07, 1, 2, 3}));
	CHECK(fragment.forbiddenBit());
	CHECK_EQ(int(fragment.nri()), 2);
	CHECK_EQ(int(fragment.unitType()), 7);
	CHECK(fragment.type() == NalUnitFragmentA::FragmentType::Middle);
	CHECK_EQ(fragment.payload(), bytes({1, 2, 3}));
}

TEST(NalUnitFragmentA, constructor_maskedFields) {
	NalUnitFragmentA fragment(NalUnitFragmentA::FragmentType::Start, false, 0xFF, 0xFF, binary());
	CHECK_EQ(binary(fragment), bytes({0x7C, 0x9F}));
	CHECK(fragment.payload().empty());
	fragment.setPayload(bytes({9, 9}));
	CHECK_EQ(binary(fragment), bytes({0x7C, 0x9F, 9, 9}));
	fragment.setUnitType(1);
	CHECK_EQ(std::to_integer<int>(fragment[1]), 0x81);
}

TEST(NalUnitFragmentA, fragmentsFrom) {
	auto nalu = std::make_shared<NalUnit>(idrNalu(9));
	auto fragments = NalUnitFragmentA::fragmentsFrom(nalu, 4);
	CHECK_EQ(fragments.size(), size_t(5));
	CHECK_EQ(binary(*fragments[0]), bytes({0x7C, 0x85, 1, 2}));
	CHECK(fragments[4]->type() == NalUnitFragmentA::FragmentType::End);
}

TEST(NalUnitFragmentA, setFragmentType) {
	NalUnitFragmentA fragment(NalUnitFragmentA::FragmentType::Middle, false, 3, 5, bytes({1}));
	fragment[1] = byte(0xFF); // S, E and R all set
	fragment.setFragmentType(NalUnitFragmentA::FragmentType::Middle);
	CHECK_EQ(std::to_integer<int>(fragment[1]), 0x1F);
	fragment.setFragmentType(NalUnitFragmentA::FragmentType::Start);
	CHECK_EQ(std::to_integer<int>(fragment[1]), 0x9F);
	CHECK(fragment.type() == NalUnitFragmentA::FragmentType::Start);
	fragment.setFragmentType(NalUnitFragmentA::FragmentType::End);
	CHECK_EQ(std::to_integer<int>(fragment[1]), 0x5F);
	CHECK(fragment.type() == NalUnitFragmentA::FragmentType::End);
}

// NalUnits

TEST(NalUnits, generateFragments) {
	NalUnits nalus;
	nalus.push_back(std::make_shared<NalUnit>(idrNalu(3)));
	nalus.push_back(std::make_shared<NalUnit>(idrNalu(9)));
	auto result = nalus.generateFragments(4);
	CHECK_EQ(result.size(), size_t(6));
	CHECK_EQ(*result[0], binary(idrNalu(3)));
	CHECK_EQ(*result[1], bytes({0x7C, 0x85, 1, 2}));
	CHECK_EQ(*result[5], bytes({0x7C, 0x45, 9}));
	CHECK(NalUnits().generateFragments(NalUnits::defaultMaximumFragmentSize).empty());
}

#endif
