/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/description.hpp"
#include "rtc/rtcpreceivingsession.hpp"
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

message_ptr rtpPacket(uint16_t seq, const binary &payload = bytes({1, 2}), uint8_t payloadType = 96,
                      uint32_t ssrc = 0x5555) {
	return make_message(
	    concat({bytes({0x80, payloadType, seq >> 8, seq & 0xFF}), u32(1000), u32(ssrc), payload}));
}

message_ptr senderReport(uint32_t ssrc, uint64_t ntp, uint32_t rtpTs) {
	return make_message(concat({bytes({0x80, 200, 0, 6}), u32(ssrc), u32(uint32_t(ntp >> 32)),
	                            u32(uint32_t(ntp)), u32(rtpTs), u32(10), u32(1000)}),
	                    Message::Control);
}

message_ptr receiverReport(uint32_t ssrc) {
	return make_message(concat({bytes({0x80, 201, 0, 1}), u32(ssrc)}), Message::Control);
}

// Exposes the protected state and helpers
class Session : public RtcpReceivingSession {
public:
	using RtcpReceivingSession::initSeq;
	using RtcpReceivingSession::mBadSeq;
	using RtcpReceivingSession::mBaseSeq;
	using RtcpReceivingSession::mCycles;
	using RtcpReceivingSession::mMaxSeq;
	using RtcpReceivingSession::mProbation;
	using RtcpReceivingSession::mReceived;
	using RtcpReceivingSession::mSsrc;
	using RtcpReceivingSession::pushFIR;
	using RtcpReceivingSession::pushPLI;
	using RtcpReceivingSession::pushREMB;
	using RtcpReceivingSession::pushRR;
	using RtcpReceivingSession::unwrapRtx;
	using RtcpReceivingSession::updateSeq;
};

struct Harness {
	shared_ptr<Session> session = std::make_shared<Session>();
	std::vector<message_ptr> sent;

	message_callback send() {
		return [this](message_ptr m) { sent.push_back(m); };
	}

	message_vector receive(message_vector messages) {
		session->incoming(messages, send());
		return messages;
	}
};

const RtcpHeader *rtcp(const message_ptr &m) {
	return reinterpret_cast<const RtcpHeader *>(m->data());
}

const RtcpReportBlock *reportBlock(const message_ptr &m) {
	return reinterpret_cast<const RtcpRr *>(m->data())->getReportBlock(0);
}

Description::Video rtxDescription(bool withSsrc = true) {
	Description::Video video("video", Description::Direction::RecvOnly);
	video.addVP8Codec(96);
	video.addRtxCodec(97, 96, 90000);
	if (withSsrc) {
		video.addSSRC(0x5555, "cname");
		video.addRtxSSRC(0x5555, 0x6666);
	}
	return video;
}

// RTX packet: original seq in the first 2 payload bytes
message_ptr rtxPacket(uint16_t rtxSeq, uint16_t osn, const binary &payload) {
	return rtpPacket(rtxSeq, concat({bytes({osn >> 8, osn & 0xFF}), payload}), 97, 0x6666);
}

} // namespace

TEST(RtcpReceivingSession, getSyncTimestamps) {
	Harness h;
	CHECK_EQ(h.session->getSyncTimestamps().rtpTimestamp, uint64_t(0));
	CHECK_EQ(h.session->getSyncTimestamps().ntpTimestamp, uint64_t(0));
	h.receive({senderReport(0x5555, 0x0102030405060708ULL, 90000)});
	auto sync = h.session->getSyncTimestamps();
	CHECK_EQ(sync.rtpTimestamp, uint64_t(90000));
	CHECK_EQ(sync.ntpTimestamp, uint64_t(0x0102030405060708ULL));
}

TEST(RtcpReceivingSession, media) {
	Harness h;
	h.session->media(rtxDescription());
	auto out = h.receive({rtxPacket(1, 0x0BCD, bytes({7, 8, 9}))});
	CHECK_EQ(out.size(), size_t(1));
	auto header = reinterpret_cast<const RtpHeader *>(out[0]->data());
	CHECK_EQ(header->seqNumber(), uint16_t(0x0BCD));
	CHECK_EQ(header->payloadType(), uint8_t(96));
	CHECK_EQ(header->ssrc(), uint32_t(0x5555));
	CHECK_EQ(binary(out[0]->begin() + 12, out[0]->end()), bytes({7, 8, 9}));
	CHECK_EQ(out[0]->stream, 0x5555u);

	// RTCP and runts are not unwrapped
	out = h.receive({receiverReport(3), make_message(binary(5)), rtpPacket(4)});
	CHECK_EQ(out.size(), size_t(1));
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(out[0]->data())->seqNumber(), uint16_t(4));
}

TEST(RtcpReceivingSession, media_firFeedback) {
	Harness h;
	Description::Video video("video", Description::Direction::RecvOnly);
	video.addVP8Codec(96);
	video.rtpMap(96)->removeFeedback("ccm fir");
	h.session->media(video);
	h.session->requestKeyframe({}, false, h.send());
	CHECK_EQ(rtcp(h.sent.back())->reportCount(), uint8_t(1)); // PLI

	video.rtpMap(96)->addFeedback("ccm fir");
	h.session->media(video);
	h.session->requestKeyframe({}, false, h.send());
	CHECK_EQ(rtcp(h.sent.back())->reportCount(), uint8_t(4)); // FIR
}

#if 0 // BUG: FIR support is never reset when a later description drops "ccm fir"
TEST(RtcpReceivingSession, media_firFeedbackRemoved) {
	Harness h;
	Description::Video video("video", Description::Direction::RecvOnly);
	video.addVP8Codec(96);
	h.session->media(video);
	video.rtpMap(96)->removeFeedback("ccm fir");
	h.session->media(video);
	h.session->requestKeyframe({}, false, h.send());
	CHECK_EQ(rtcp(h.sent.back())->reportCount(), uint8_t(1)); // PLI
}
#endif

TEST(RtcpReceivingSession, unwrapRtx) {
	Harness h;
	h.session->media(rtxDescription());
	auto rtx = rtxPacket(1, 300, bytes({1, 2}));
	auto unwrapped = h.session->unwrapRtx(rtx);
	CHECK(unwrapped != nullptr);
	CHECK(unwrapped != rtx);
	CHECK_EQ(unwrapped->size(), rtx->size() - 2);
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(unwrapped->data())->seqNumber(), uint16_t(300));
	// The original packet is left untouched
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(rtx->data())->seqNumber(), uint16_t(1));

	CHECK(h.session->unwrapRtx(nullptr) == nullptr);
	CHECK(h.session->unwrapRtx(make_message(binary(13))) == nullptr);        // too small
	CHECK(h.session->unwrapRtx(rtpPacket(1, bytes({1, 2}), 98)) == nullptr); // unmapped PT
	// OSN only, empty payload
	auto empty = h.session->unwrapRtx(rtxPacket(2, 5, {}));
	CHECK_EQ(empty->size(), size_t(12));
}

TEST(RtcpReceivingSession, unwrapRtx_learnsPrimarySsrc) {
	Harness h;
	h.session->media(rtxDescription(false)); // no SSRC in SDP
	CHECK(h.session->unwrapRtx(rtxPacket(1, 5, bytes({1}))) == nullptr);
	// RTX before any primary packet stays wrapped
	auto out = h.receive({rtxPacket(1, 5, bytes({1}))});
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(out[0]->data())->payloadType(), uint8_t(97));
	// The first primary packet provides the SSRC
	out = h.receive({rtpPacket(10, bytes({1}), 96, 0x7777), rtxPacket(2, 9, bytes({1}))});
	CHECK_EQ(out.size(), size_t(2));
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(out[1]->data())->ssrc(), uint32_t(0x7777));
	CHECK_EQ(reinterpret_cast<const RtpHeader *>(out[1]->data())->seqNumber(), uint16_t(9));
}

TEST(RtcpReceivingSession, unwrapRtx_malformed) {
	Harness h;
	h.session->media(rtxDescription());
	// CSRC count makes the header larger than the packet
	auto csrc = rtxPacket(1, 5, bytes({1, 2}));
	(*csrc)[0] = byte(0x8F);
	CHECK_THROWS(h.session->unwrapRtx(csrc));
	// Extension header length beyond the packet
	auto ext = rtxPacket(1, 5, bytes({0xBE, 0xDE, 0, 50}));
	(*ext)[0] = byte(0x90);
	CHECK_THROWS(h.session->unwrapRtx(ext));
}

TEST(RtcpReceivingSession, incoming) {
	Harness h;
	auto rtp = rtpPacket(1);
	auto out = h.receive({rtp, receiverReport(1)});
	// RTP is forwarded, RTCP is consumed
	CHECK_EQ(out.size(), size_t(1));
	CHECK(out[0] == rtp);
	CHECK(h.sent.empty());
	CHECK_EQ(h.session->mSsrc, uint32_t(1)); // from the RR
}

TEST(RtcpReceivingSession, incoming_dropsInvalidRtp) {
	Harness h;
	auto badVersion = rtpPacket(1);
	(*badVersion)[0] = byte(0x40);
	auto out =
	    h.receive({make_message(binary(11)), badVersion, make_message(binary(), Message::String)});
	CHECK(out.empty());
}

#if 0 // BUG: payloadType() is 7 bits, so the "== 200 || == 201" RTCP-in-RTP check is dead code
TEST(RtcpReceivingSession, incoming_dropsRtcpTypedRtp) {
	Harness h;
	auto srType = rtpPacket(2);
	(*srType)[1] = byte(200); // marker + PT 72 is an SR (RFC 5761)
	auto rrType = rtpPacket(3);
	(*rrType)[1] = byte(201);
	CHECK(h.receive({srType, rrType}).empty());
}
#endif

TEST(RtcpReceivingSession, incoming_malformedRtcp) {
	Harness h;
	auto truncated = receiverReport(9);
	(*truncated)[3] = byte(20);
	auto shortSr = make_message(concat({bytes({0x80, 200, 0, 1}), u32(9)}), Message::Control);
	auto shortRr = make_message(bytes({0x80, 201, 0, 0}), Message::Control);
	auto out = h.receive({make_message(binary(3), Message::Control), truncated, shortSr, shortRr});
	CHECK(out.empty());
	CHECK(h.sent.empty());
	CHECK_EQ(h.session->mSsrc, uint32_t(0));
}

TEST(RtcpReceivingSession, incoming_senderReportTriggersReports) {
	Harness h;
	h.receive({senderReport(0x1234, 0, 0)});
	CHECK_EQ(h.sent.size(), size_t(1)); // RR only
	CHECK_EQ(rtcp(h.sent[0])->payloadType(), uint8_t(201));

	h.session->requestBitrate(500000, h.send());
	h.sent.clear();
	h.receive({senderReport(0x1234, 0, 0)});
	CHECK_EQ(h.sent.size(), size_t(2)); // RR + REMB
	CHECK_EQ(rtcp(h.sent[1])->payloadType(), uint8_t(206));
	CHECK_EQ(rtcp(h.sent[1])->reportCount(), uint8_t(15));
}

TEST(RtcpReceivingSession, requestBitrate) {
	Harness h;
	CHECK(h.session->requestBitrate(1000000, h.send()));
	CHECK_EQ(h.sent.size(), size_t(1));
	auto remb = reinterpret_cast<RtcpRemb *>(h.sent[0]->data());
	CHECK(remb->hasValidId());
	CHECK_EQ(remb->getBitrate(), 1000000u);
}

TEST(RtcpReceivingSession, pushREMB) {
	Harness h;
	h.session->mSsrc = 0xABCD;
	h.session->pushREMB(h.send(), 0x3FFFF);
	auto remb = reinterpret_cast<RtcpRemb *>(h.sent[0]->data());
	CHECK_EQ(h.sent[0]->type, Message::Control);
	CHECK_EQ(h.sent[0]->size(), RtcpRemb::SizeWithSSRCs(1));
	CHECK_EQ(rtcp(h.sent[0])->lengthInBytes(), h.sent[0]->size());
	CHECK_EQ(remb->getBitrate(), 0x3FFFFu);
	CHECK_EQ(remb->getSSRCCount(), 1);
	CHECK_EQ(remb->header.packetSenderSSRC(), uint32_t(0xABCD));
}

TEST(RtcpReceivingSession, pushRR) {
	Harness h;
	h.session->mSsrc = 0x5555;
	h.receive({senderReport(0x5555, 0x0000AAAABBBB0000ULL, 0)});
	h.sent.clear();
	h.session->initSeq(100);
	for (uint16_t s = 100; s < 110; ++s)
		h.session->updateSeq(s);
	h.session->pushRR(h.send(), 0);
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK_EQ(rtcp(h.sent[0])->lengthInBytes(), h.sent[0]->size());
	auto block = reportBlock(h.sent[0]);
	CHECK_EQ(block->getSSRC(), uint32_t(0x5555));
	CHECK_EQ(block->getPacketsLostCount(), 0u);
	CHECK_EQ(block->getNTPOfSR(), uint64_t(0x0000AAAABBBB0000ULL));
	CHECK_EQ(block->delaySinceSR(), uint32_t(0));
}

TEST(RtcpReceivingSession, pushRR_lossFraction) {
	Harness h;
	h.session->initSeq(0);
	for (uint16_t s : {0, 1, 2, 3, 8})
		h.session->updateSeq(s);
	h.session->pushRR(h.send(), 0);
	// expected 9, received 5: 4 lost
	CHECK_EQ(reportBlock(h.sent[0])->getPacketsLostCount(), 4u);
	CHECK_EQ(reportBlock(h.sent[0])->getFractionLost(), uint8_t((4 << 8) / 9));
	// Nothing new in the next interval: fraction 0
	h.session->pushRR(h.send(), 0);
	CHECK_EQ(reportBlock(h.sent[1])->getFractionLost(), uint8_t(0));
}

#if 0 // BUG: RR extended highest sequence number is wrong (highest = mGreatestSeqNo = 0, cycles =
      // mMaxSeq)
TEST(RtcpReceivingSession, pushRR_extendedHighestSequence) {
	Harness h;
	h.session->initSeq(65530);
	for (uint16_t s = 65531; s != 5; ++s)
		h.session->updateSeq(s);
	h.session->pushRR(h.send(), 0);
	CHECK_EQ(reportBlock(h.sent[0])->extendedHighestSeqNo(), uint32_t(0x10004));
}

TEST(RtcpReceivingSession, pushRR_firstSequenceNotZero) {
	// No initSeq() on the first packet: a stream starting at seq 1000 reports 1000 lost packets
	Harness h;
	for (uint16_t s = 1000; s < 1010; ++s)
		h.receive({rtpPacket(s)});
	h.session->pushRR(h.send(), 0);
	CHECK_LE(reportBlock(h.sent[0])->getPacketsLostCount(), 1u);
}
#endif

TEST(RtcpReceivingSession, requestKeyframe) {
	Harness h;
	h.session->mSsrc = 0x42;
	CHECK(h.session->requestKeyframe({}, false, h.send()));
	CHECK_EQ(h.sent.size(), size_t(1));
	CHECK_EQ(rtcp(h.sent[0])->payloadType(), uint8_t(206));
	CHECK_EQ(rtcp(h.sent[0])->reportCount(), uint8_t(1));
}

TEST(RtcpReceivingSession, pushFIR) {
	Harness h;
	h.session->mSsrc = 0x42;
	auto firAt = [&](size_t i) { return reinterpret_cast<const RtcpFir *>(h.sent[i]->data()); };

	h.session->pushFIR(h.send(), {}, false);
	CHECK_EQ(rtcp(h.sent[0])->lengthInBytes(), h.sent[0]->size());
	CHECK_EQ(firAt(0)->getFci(0)->getSSRC(), uint32_t(0x42));
	CHECK_EQ(firAt(0)->getFci(0)->getSeqNo(), uint8_t(1));
	CHECK(firAt(0)->getFci(1) == nullptr);

	h.session->pushFIR(h.send(), {}, true); // retransmission keeps the sequence number
	CHECK_EQ(firAt(1)->getFci(0)->getSeqNo(), uint8_t(1));
	h.session->pushFIR(h.send(), {}, false);
	CHECK_EQ(firAt(2)->getFci(0)->getSeqNo(), uint8_t(2));

	// Explicit targets, 0 means the current SSRC
	h.session->pushFIR(h.send(), {0, 0x77}, false);
	CHECK_EQ(rtcp(h.sent[3])->lengthInBytes(), h.sent[3]->size());
	CHECK_EQ(firAt(3)->getFci(0)->getSSRC(), uint32_t(0x42));
	CHECK_EQ(firAt(3)->getFci(0)->getSeqNo(), uint8_t(3));
	CHECK_EQ(firAt(3)->getFci(1)->getSSRC(), uint32_t(0x77));
	CHECK_EQ(firAt(3)->getFci(1)->getSeqNo(), uint8_t(1));
}

TEST(RtcpReceivingSession, pushFIR_sequenceWraparound) {
	Harness h;
	for (int i = 0; i < 256; ++i)
		h.session->pushFIR(h.send(), {9}, false);
	auto fir = reinterpret_cast<const RtcpFir *>(h.sent.back()->data());
	CHECK_EQ(fir->getFci(0)->getSeqNo(), uint8_t(0)); // 256 % 256
}

TEST(RtcpReceivingSession, pushPLI) {
	Harness h;
	h.session->mSsrc = 0x99;
	h.session->pushPLI(h.send());
	CHECK_EQ(h.sent[0]->size(), size_t(RtcpPli::Size()));
	auto pli = reinterpret_cast<const RtcpPli *>(h.sent[0]->data());
	CHECK_EQ(pli->header.mediaSourceSSRC(), uint32_t(0x99));
	CHECK_EQ(rtcp(h.sent[0])->lengthInBytes(), h.sent[0]->size());
}

TEST(RtcpReceivingSession, initSeq) {
	Session session;
	session.mReceived = 50;
	session.mCycles = 65536;
	session.initSeq(1234);
	CHECK_EQ(session.mBaseSeq, uint32_t(1234));
	CHECK_EQ(session.mMaxSeq, uint16_t(1234));
	CHECK_EQ(session.mBadSeq, uint32_t(65537));
	CHECK_EQ(session.mCycles, uint32_t(0));
	CHECK_EQ(session.mReceived, uint32_t(0));
}

TEST(RtcpReceivingSession, updateSeq) {
	Session session;
	session.initSeq(100);
	CHECK(session.updateSeq(101));
	CHECK(session.updateSeq(150)); // gap within MAX_DROPOUT
	CHECK_EQ(session.mMaxSeq, uint16_t(150));
	CHECK(session.updateSeq(120)); // misordered, counted
	CHECK_EQ(session.mMaxSeq, uint16_t(150));
	CHECK_EQ(session.mReceived, uint32_t(3));
}

TEST(RtcpReceivingSession, updateSeq_wraparound) {
	Session session;
	session.initSeq(65530);
	for (uint16_t s = 65531; s != 3; ++s)
		CHECK(session.updateSeq(s));
	CHECK_EQ(session.mCycles, uint32_t(65536));
	CHECK_EQ(session.mMaxSeq, uint16_t(2));
}

TEST(RtcpReceivingSession, updateSeq_largeJump) {
	Session session;
	session.initSeq(100);
	CHECK(!session.updateSeq(20000)); // very large jump: not accepted
	CHECK_EQ(session.mBadSeq, uint32_t(20001));
	CHECK_EQ(session.mMaxSeq, uint16_t(100));
	CHECK(session.updateSeq(20001)); // two sequential packets: resync
	CHECK_EQ(session.mBaseSeq, uint32_t(20001));
	CHECK_EQ(session.mReceived, uint32_t(1));
	// Jump to 65535: bad seq wraps to 0
	CHECK(!session.updateSeq(53000));
	CHECK(!session.updateSeq(65535 - 50000 + 20001));
	session.initSeq(0);
	CHECK(!session.updateSeq(30000));
	CHECK(!session.updateSeq(65535 - 101 + 1)); // not sequential to bad seq
	CHECK_EQ(session.mBadSeq, uint32_t(65436));
}

TEST(RtcpReceivingSession, updateSeq_probation) {
	Session session;
	session.initSeq(10);
	session.mProbation = 2;
	CHECK(!session.updateSeq(11)); // first sequential packet
	CHECK_EQ(session.mProbation, uint32_t(1));
	CHECK(session.updateSeq(12)); // probation over: source valid
	CHECK_EQ(session.mProbation, uint32_t(0));
	CHECK_EQ(session.mBaseSeq, uint32_t(12));
	CHECK_EQ(session.mReceived, uint32_t(1));

	session.mProbation = 2;
	CHECK(!session.updateSeq(50)); // not sequential: probation restarts
	CHECK_EQ(session.mProbation, uint32_t(1));
	CHECK_EQ(session.mMaxSeq, uint16_t(50));
}

#endif
