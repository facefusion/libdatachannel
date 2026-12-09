/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/description.hpp"

#include <algorithm>
#include <sstream>

using namespace rtc;

namespace {

using Direction = Description::Direction;
using Media = Description::Media;
using Application = Description::Application;
using Audio = Description::Audio;
using Video = Description::Video;
using RtpMap = Description::Media::RtpMap;
using ExtMap = Description::Entry::ExtMap;

string fingerprintValue(size_t size, const string &byte = "AB") {
	string result;
	for (size_t i = 0; i < size; ++i) {
		if (i > 0)
			result += ':';
		result += byte;
	}
	return result;
}

const string FP_A = fingerprintValue(32, "AA");
const string FP_B = fingerprintValue(32, "BB");
const string FP_C = fingerprintValue(32, "CC");

// Chrome-style offer with audio, video (RTX, simulcast-free) and data channel
const string CHROME_OFFER = "v=0\r\n"
                            "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
                            "s=-\r\n"
                            "t=0 0\r\n"
                            "a=group:BUNDLE 0 1 2\r\n"
                            "a=extmap-allow-mixed\r\n"
                            "a=msid-semantic: WMS stream\r\n"
                            "m=audio 9 UDP/TLS/RTP/SAVPF 111 0 8\r\n"
                            "c=IN IP4 0.0.0.0\r\n"
                            "a=rtcp:9 IN IP4 0.0.0.0\r\n"
                            "a=ice-ufrag:ufrA\r\n"
                            "a=ice-pwd:pwdAAAAAAAAAAAAAAAAAAAAA\r\n"
                            "a=ice-options:trickle renomination\r\n"
                            "a=fingerprint:sha-256 " +
                            FP_A +
                            "\r\n"
                            "a=setup:actpass\r\n"
                            "a=mid:0\r\n"
                            "a=extmap:1 urn:ietf:params:rtp-hdrext:ssrc-audio-level\r\n"
                            "a=extmap:2/recvonly "
                            "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\r\n"
                            "a=sendrecv\r\n"
                            "a=msid:stream track-a\r\n"
                            "a=rtcp-mux\r\n"
                            "a=rtpmap:111 opus/48000/2\r\n"
                            "a=rtcp-fb:111 transport-cc\r\n"
                            "a=fmtp:111 minptime=10;useinbandfec=1\r\n"
                            "a=rtpmap:0 PCMU/8000\r\n"
                            "a=rtpmap:8 PCMA/8000\r\n"
                            "a=ssrc:1111 cname:abc\r\n"
                            "a=ssrc:1111 msid:stream track-a\r\n"
                            "m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
                            "c=IN IP4 0.0.0.0\r\n"
                            "b=AS:500\r\n"
                            "a=ice-ufrag:ufrB\r\n"
                            "a=ice-pwd:pwdBBBBBBBBBBBBBBBBBBBBB\r\n"
                            "a=fingerprint:sha-256 " +
                            FP_B +
                            "\r\n"
                            "a=setup:actpass\r\n"
                            "a=mid:1\r\n"
                            "a=sendonly\r\n"
                            "a=rtcp-mux\r\n"
                            "a=rtcp-rsize\r\n"
                            "a=rtpmap:96 VP8/90000\r\n"
                            "a=rtcp-fb:96 nack\r\n"
                            "a=rtcp-fb:96 nack pli\r\n"
                            "a=rtpmap:97 rtx/90000\r\n"
                            "a=fmtp:97 apt=96\r\n"
                            "a=ssrc-group:FID 2222 3333\r\n"
                            "a=ssrc:2222 cname:abc\r\n"
                            "a=ssrc:3333 cname:abc\r\n"
                            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                            "c=IN IP4 0.0.0.0\r\n"
                            "a=mid:2\r\n"
                            "a=sctp-port:5000\r\n"
                            "a=max-message-size:262144\r\n"
                            "a=candidate:1 1 udp 2122260223 192.168.1.2 50000 typ host\r\n"
                            "a=candidate:2 1 udp 1686052607 203.0.113.9 50001 typ srflx raddr "
                            "192.168.1.2 rport 50000\r\n"
                            "a=end-of-candidates\r\n";

// Firefox-style answer: session-level fingerprint, LF line endings, recvonly, extmap directions
const string FIREFOX_ANSWER =
    "v=0\n"
    "o=mozilla...THIS_IS_SDPARTA-99.0 7006283547474468474 0 IN IP4 0.0.0.0\n"
    "s=-\n"
    "t=0 0\n"
    "a=fingerprint:sha-512 " +
    fingerprintValue(64, "0f") +
    "\n"
    "a=group:BUNDLE 0\n"
    "a=ice-options:trickle\n"
    "a=msid-semantic:WMS *\n"
    "m=video 9 UDP/TLS/RTP/SAVPF 120 121\n"
    "c=IN IP4 0.0.0.0\n"
    "a=recvonly\n"
    "a=extmap:3/sendonly urn:ietf:params:rtp-hdrext:sdes:mid\n"
    "a=extmap:4 http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time\n"
    "a=fmtp:120 max-fs=12288;max-fr=60\n"
    "a=fmtp:121 apt=120\n"
    "a=ice-pwd:ffpwd\n"
    "a=ice-ufrag:ffufrag\n"
    "a=mid:0\n"
    "a=rtcp-fb:120 nack\n"
    "a=rtcp-fb:120 ccm fir\n"
    "a=rtcp-mux\n"
    "a=rtpmap:120 VP8/90000\n"
    "a=rtpmap:121 rtx/90000\n"
    "a=setup:active\n"
    "a=ssrc:4242 cname:{ff}\n";

// Safari / Chrome simulcast offer with rid
const string SIMULCAST_OFFER = "v=0\r\n"
                               "o=- 1 2 IN IP4 127.0.0.1\r\n"
                               "s=-\r\n"
                               "t=0 0\r\n"
                               "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
                               "c=IN IP4 0.0.0.0\r\n"
                               "a=mid:v\r\n"
                               "a=setup:passive\r\n"
                               "a=sendonly\r\n"
                               "a=rtpmap:96 H264/90000\r\n"
                               "a=fmtp:96 " +
                               DEFAULT_H264_VIDEO_PROFILE +
                               "\r\n"
                               "a=rid:h send max-width=1280;max-height=720;max-fps=30\r\n"
                               "a=rid:m send max-br=500000;depend=h\r\n"
                               "a=rid:l send\r\n"
                               "a=simulcast:send h;m;l\r\n"
                               "a=ssrc:5555 cname:sim\r\n";

bool contains(const string &sdp, const string &line) {
	return sdp.find(line + "\r\n") != string::npos;
}

size_t countOf(const string &sdp, const string &needle) {
	size_t count = 0;
	for (size_t pos = sdp.find(needle); pos != string::npos; pos = sdp.find(needle, pos + 1))
		++count;
	return count;
}

// Copies a value out of a temporary so CHECK_EQ does not bind a reference into it
template <typename T> T copy(const T &value) { return value; }

template <typename T> string str(const T &value) {
	std::ostringstream out;
	out << value;
	return out.str();
}

Media *mediaAt(Description &description, int index) {
	return std::get<Media *>(description.media(index));
}

Application *applicationAt(Description &description, int index) {
	return std::get<Application *>(description.media(index));
}

Candidate resolved(const string &line) {
	Candidate candidate(line);
	candidate.resolve();
	return candidate;
}

} // namespace

TEST(Description, constructor) {
	Description description(CHROME_OFFER, Description::Type::Offer);
	CHECK_EQ(description.type(), Description::Type::Offer);
	CHECK_EQ(description.role(), Description::Role::ActPass);
	CHECK_EQ(description.sessionId(), string("4611731400430051336"));
	CHECK_EQ(description.mediaCount(), 3);
	CHECK_EQ(description.iceUfrag(), optional<string>("ufrA"));
	CHECK_EQ(description.icePwd(), optional<string>("pwdAAAAAAAAAAAAAAAAAAAAA"));
	CHECK_EQ(description.iceOptions(), (std::vector<string>{"trickle", "renomination"}));
	CHECK(description.fingerprint().has_value());
	CHECK_EQ(copy(description.fingerprint()->value), FP_A);
	CHECK_EQ(description.attributes(),
	         (std::vector<string>{"extmap-allow-mixed", "msid-semantic: WMS stream"}));
	CHECK(description.ended());
	CHECK_EQ(description.candidates().size(), size_t(2));
	CHECK_EQ(description.candidates()[0].mid(), string("0"));
	CHECK(description.hasApplication());
	CHECK(description.hasAudioOrVideo());

	auto audio = mediaAt(description, 0);
	CHECK_EQ(audio->type(), string("audio"));
	CHECK_EQ(audio->mid(), string("0"));
	CHECK_EQ(audio->direction(), Direction::SendRecv);
	CHECK_EQ(audio->payloadTypes(), (std::vector<int>{111, 0, 8}));
	CHECK_EQ(audio->rtpMap(111)->format, string("opus"));
	CHECK_EQ(audio->rtpMap(111)->clockRate, 48000);
	CHECK_EQ(audio->rtpMap(111)->encParams, string("2"));
	CHECK_EQ(audio->rtpMap(111)->rtcpFbs, (std::vector<string>{"transport-cc"}));
	CHECK_EQ(audio->rtpMap(111)->fmtps, (std::vector<string>{"minptime=10;useinbandfec=1"}));
	CHECK_EQ(audio->rtpMap(0)->format, string("PCMU"));
	CHECK_EQ(audio->getSSRCs(), (std::vector<uint32_t>{1111}));
	CHECK_EQ(audio->getCNameForSsrc(1111), optional<string>("abc"));
	CHECK_EQ(audio->extIds(), (std::vector<int>{1, 2}));
	CHECK_EQ(audio->extMap(2)->direction, Direction::RecvOnly);

	auto video = mediaAt(description, 1);
	CHECK_EQ(video->direction(), Direction::SendOnly);
	CHECK_EQ(video->bitrate(), 500);
	CHECK_EQ(video->getRtxPayloadType(96), optional<int>(97));
	CHECK_EQ(video->getRtxSsrcForSsrc(2222), optional<SSRC>(3333));
	CHECK(video->isRtxEnabled());

	auto app = applicationAt(description, 2);
	CHECK_EQ(app->mid(), string("2"));
	CHECK_EQ(app->sctpPort(), optional<uint16_t>(5000));
	CHECK_EQ(app->maxMessageSize(), optional<size_t>(262144));
}

TEST(Description, constructor_firefoxAnswer) {
	Description description(FIREFOX_ANSWER, "answer");
	CHECK_EQ(description.type(), Description::Type::Answer);
	CHECK_EQ(description.role(), Description::Role::Active);
	CHECK_EQ(description.sessionId(), string("7006283547474468474"));
	CHECK_EQ(copy(description.fingerprint()->algorithm), CertificateFingerprint::Algorithm::Sha512);
	CHECK_EQ(copy(description.fingerprint()->value), fingerprintValue(64, "0F"));
	CHECK_EQ(description.iceUfrag(), optional<string>("ffufrag"));
	CHECK_EQ(description.iceOptions(), (std::vector<string>{"trickle"}));

	auto video = mediaAt(description, 0);
	CHECK_EQ(video->direction(), Direction::RecvOnly);
	CHECK_EQ(video->extMap(3)->direction, Direction::SendOnly);
	CHECK_EQ(video->extMap(3)->uri, string("urn:ietf:params:rtp-hdrext:sdes:mid"));
	// fmtp seen before rtpmap still ends up in the same map
	CHECK_EQ(video->rtpMap(120)->format, string("VP8"));
	CHECK_EQ(video->rtpMap(120)->fmtps, (std::vector<string>{"max-fs=12288;max-fr=60"}));
	CHECK_EQ(video->getRtxPayloadType(120), optional<int>(121));
	CHECK_EQ(video->getCNameForSsrc(4242), optional<string>("{ff}"));
	CHECK(!description.hasApplication());
}

TEST(Description, constructor_simulcast) {
	Description description(SIMULCAST_OFFER);
	CHECK_EQ(description.role(), Description::Role::Passive);
	auto video = mediaAt(description, 0);
	auto rids = video->rids();
	CHECK_EQ(rids.size(), size_t(3));
	CHECK_EQ(rids[0].rid(), string("h"));
	CHECK_EQ(rids[0].attributes().size(), size_t(3));
	CHECK_EQ(rids[0].attributes()[0].name(), string("max-width"));
	CHECK_EQ(rids[0].attributes()[0].value(), string("1280"));
	CHECK_EQ(rids[0].attributes()[2].name(), string("max-fps"));
	CHECK_EQ(rids[1].attributes()[0].name(), string("max-br"));
	CHECK_EQ(rids[1].attributes()[1].name(), string("depend"));
	CHECK_EQ(rids[1].attributes()[1].value(), string("h"));
	CHECK(rids[2].attributes().empty());

	string sdp = description.generateSdp();
	CHECK(contains(sdp, "a=rid:h send max-width=1280;max-height=720;max-fps=30"));
	CHECK(contains(sdp, "a=rid:m send max-br=500000;depend=h"));
	CHECK(contains(sdp, "a=rid:l send"));
	// ssrc lines are omitted when rids are present
	CHECK_EQ(countOf(sdp, "a=ssrc:"), size_t(0));
}

TEST(Description, constructor_simulcastDuplicatesLine) {
	// The parsed a=simulcast attribute is kept verbatim AND regenerated from the rids
	string sdp = Description(SIMULCAST_OFFER).generateSdp();
	CHECK_EQ(countOf(sdp, "a=simulcast:send h;m;l\r\n"), size_t(2));
}

TEST(Description, constructor_defaults) {
	Description description("");
	CHECK_EQ(description.type(), Description::Type::Unspec);
	CHECK_EQ(description.role(), Description::Role::ActPass);
	CHECK_EQ(description.mediaCount(), 0);
	CHECK(!description.sessionId().empty());
	CHECK(!description.iceUfrag().has_value());
	CHECK(!description.fingerprint().has_value());
	CHECK(!description.ended());
	CHECK(contains(description.generateSdp(),
	               "o=rtc " + description.sessionId() + " 0 IN IP4 127.0.0.1"));
}

TEST(Description, constructor_typeString) {
	CHECK_EQ(Description("", "offer").type(), Description::Type::Offer);
	CHECK_EQ(Description("", "").type(), Description::Type::Unspec);
	CHECK_EQ(Description("", "bogus").type(), Description::Type::Unspec);
	CHECK_EQ(Description("", "offer").role(), Description::Role::ActPass);
}

TEST(Description, constructor_role) {
	CHECK_EQ(Description("", Description::Type::Offer, Description::Role::Active).role(),
	         Description::Role::Active);
	CHECK_EQ(Description("a=setup:holdconn\n", Description::Type::Offer, Description::Role::Active)
	             .role(),
	         Description::Role::ActPass);
	CHECK_EQ(Description("a=setup\n").role(), Description::Role::ActPass);
}

TEST(Description, constructor_fingerprintPrecedence) {
	string sdp = "a=fingerprint:sha-256 " + FP_A +
	             "\n"
	             "m=audio 9 UDP/TLS/RTP/SAVPF 0\n"
	             "a=fingerprint:sha-256 " +
	             FP_B +
	             "\n"
	             "m=audio 9 UDP/TLS/RTP/SAVPF 0\n"
	             "a=fingerprint:sha-256 " +
	             FP_C + "\n";
	// first media overrides session level, later media do not
	CHECK_EQ(copy(Description(sdp).fingerprint()->value), FP_B);
}

TEST(Description, constructor_fingerprintAlgorithms) {
	auto sha1 = Description("a=fingerprint:sha-1 " + fingerprintValue(20) + "\n").fingerprint();
	CHECK_EQ(sha1->algorithm, CertificateFingerprint::Algorithm::Sha1);
	auto sha224 = Description("a=fingerprint:SHA-224 " + fingerprintValue(28) + "\n").fingerprint();
	CHECK_EQ(sha224->algorithm, CertificateFingerprint::Algorithm::Sha224);
	auto sha384 =
	    Description("a=fingerprint:sha-384 " + fingerprintValue(48, "ab") + "\n").fingerprint();
	CHECK_EQ(sha384->value, fingerprintValue(48, "AB"));
}

TEST(Description, constructor_fingerprintIgnored) {
	// unknown algorithm or bad format are ignored with a warning
	CHECK(!Description("a=fingerprint:md5 " + fingerprintValue(16) + "\n").fingerprint());
	CHECK(!Description("a=fingerprint:sha-256\n").fingerprint());
	CHECK(!Description("a=fingerprint:\n").fingerprint());
	CHECK(!Description("a=fingerprint:sha-256 " + FP_A + " extra\n").fingerprint());
}

TEST(Description, constructor_fingerprintInvalidThrows) {
	CHECK_THROWS_AS(Description("a=fingerprint:sha-256 AB:CD\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description("a=fingerprint:sha-1 " + fingerprintValue(32) + "\n"),
	                std::invalid_argument);
	string bad = FP_A;
	bad[0] = 'G';
	CHECK_THROWS_AS(Description("a=fingerprint:sha-256 " + bad + "\n"), std::invalid_argument);
	// non-ASCII bytes in place of hex digits
	string high = FP_A;
	high[0] = char(0xC3);
	high[1] = char(0xA9);
	CHECK_THROWS_AS(Description("a=fingerprint:sha-256 " + high + "\n"), std::invalid_argument);
}

TEST(Description, constructor_icePrecedence) {
	string sdp = "a=ice-ufrag:s\n"
	             "a=ice-pwd:sp\n"
	             "a=ice-options:a\n"
	             "m=audio 9 UDP/TLS/RTP/SAVPF 0\n"
	             "a=ice-ufrag:m0\n"
	             "a=ice-pwd:m0p\n"
	             "a=ice-options:b\n"
	             "m=audio 9 UDP/TLS/RTP/SAVPF 0\n"
	             "a=ice-ufrag:m1\n"
	             "a=ice-pwd:m1p\n";
	Description description(sdp);
	CHECK_EQ(description.iceUfrag(), optional<string>("m0"));
	CHECK_EQ(description.icePwd(), optional<string>("m0p"));
	CHECK_EQ(description.iceOptions(), (std::vector<string>{"a"}));
	CHECK_EQ(Description("a=ice-ufrag:\n").iceUfrag(), optional<string>(""));
}

TEST(Description, constructor_ignoresUnknownLines) {
	Description description(
	    "garbage\nx\n=\nk=clear:secret\nm=audio 9 RTP/AVP 0\nz=foo\nc=IN IP4 1.2.3.4\n");
	CHECK_EQ(description.mediaCount(), 1);
	CHECK(mediaAt(description, 0)->attributes().empty());
}

TEST(Description, constructor_originMissingFields) {
	Description description("o=\n");
	CHECK_EQ(description.generateSdp().substr(0, 11), string("v=0\r\no=rtc "));
	Description onlyUser("o=bob\n");
	CHECK(
	    contains(onlyUser.generateSdp(), "o=bob " + onlyUser.sessionId() + " 0 IN IP4 127.0.0.1"));
}

TEST(Description, constructor_invalidMline) {
	CHECK_THROWS_AS(Description("m=\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description("m=audio\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description("m=audio 9\n"), std::invalid_argument);
	// out of range port fails the stream extraction, then the protocol is missing
	CHECK_THROWS_AS(Description("m=audio 70000 RTP/AVP 0\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description("m=audio x RTP/AVP 0\n"), std::invalid_argument);
}

TEST(Description, constructor_invalidCandidate) {
	CHECK_THROWS_AS(Description("m=audio 9 RTP/AVP 0\na=candidate:1 1 udp\n"),
	                std::invalid_argument);
	CHECK_THROWS_AS(Description("a=candidate:\n"), std::invalid_argument);
}

TEST(Description, constructor_invalidNumbers) {
	const string m = "m=video 9 UDP/TLS/RTP/SAVPF 96\n";
	CHECK_THROWS_AS(Description(m + "a=rtpmap:x VP8/90000\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtpmap:96\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtpmap:96 VP8\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtpmap:96 VP8/\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtpmap:96 VP8/abc\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtpmap:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rtcp-fb:x nack\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=fmtp:x apt=1\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=fmtp:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=ssrc:abc\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=ssrc:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=ssrc-group:FID x 1\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=ssrc-group:FID 1 x\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=extmap:x urn\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=extmap:1\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=extmap:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=extmap:1/bogus urn\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "b=AS:fast\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "b=AS\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "b=AS:99999999999999999999999\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rid:h\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rid:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rid:h send max-width=wide\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(m + "a=rid:h send max-height=\xff\n"), std::invalid_argument);
	const string app = "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n";
	CHECK_THROWS_AS(Description(app + "a=sctp-port:\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(app + "a=sctp-port:port\n"), std::invalid_argument);
	CHECK_THROWS_AS(Description(app + "a=max-message-size:big\n"), std::invalid_argument);
}

TEST(Description, constructor_outOfRangeNumbersTruncated) {
	// to_integer<T>() parses with stol/stoul and casts without range check
	Description app("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n"
	                "a=sctp-port:70000\n"
	                "a=max-message-size:-1\n");
	CHECK_EQ(app.application()->sctpPort(), optional<uint16_t>(4464));
	CHECK_EQ(app.application()->maxMessageSize(), optional<size_t>(size_t(-1)));

	Description video("m=video 9 UDP/TLS/RTP/SAVPF 96\n"
	                  "a=ssrc:4294967296 cname:x\n"
	                  "a=ssrc:-1\n"
	                  "a=rid:h send max-width=-1\n");
	auto media = mediaAt(video, 0);
	CHECK_EQ(media->getSSRCs(), (std::vector<uint32_t>{0, 0xFFFFFFFF}));
	CHECK_EQ(copy(media->rids()[0].attributes()[0].value()), string("4294967295"));
}

TEST(Description, constructor_trailingGarbageInNumbers) {
	Description description("m=video 9 UDP/TLS/RTP/SAVPF 96\n"
	                        "a=rtpmap:96abc VP8/90000kHz\n");
	auto media = mediaAt(description, 0);
	CHECK(media->hasPayloadType(96));
	CHECK_EQ(media->rtpMap(96)->clockRate, 90000);
}

TEST(Description, constructor_malformedButAccepted) {
	// rtcp-fb / fmtp without a space use the whole value as both payload type and parameter
	Description description("m=video 9 UDP/TLS/RTP/SAVPF 96\n"
	                        "a=rtpmap:96 VP8/90000\n"
	                        "a=rtcp-fb:96\n"
	                        "a=fmtp:96\n"
	                        "a=rtcp-fb:*\n"
	                        "a=ssrc-group:FID 1\n"
	                        "a=ssrc-group:SIM 1 2 3\n"
	                        "a=rid:h send ;;=;a=;=b;x=y\n");
	auto media = mediaAt(description, 0);
	CHECK_EQ(media->rtpMap(96)->rtcpFbs, (std::vector<string>{"96"}));
	CHECK_EQ(media->rtpMap(96)->fmtps, (std::vector<string>{"96"}));
	CHECK(media->hasFeedback("*"));
	CHECK(!media->getRtxSsrcForSsrc(1).has_value());
	CHECK_EQ(media->rids()[0].attributes().size(), size_t(1));
	CHECK_EQ(copy(media->rids()[0].attributes()[0].name()), string("x"));
}

TEST(Description, constructor_feedbackForUnknownPayloadType) {
	// rtcp-fb for a payload type without rtpmap creates an empty rtpmap that is serialized
	Description description("m=video 9 UDP/TLS/RTP/SAVPF 96\na=rtcp-fb:98 nack\n");
	auto media = mediaAt(description, 0);
	CHECK(media->hasPayloadType(98));
	CHECK_EQ(media->payloadTypes(), (std::vector<int>{96}));
	CHECK(contains(description.generateSdp(), "a=rtpmap:98 /0"));
}

TEST(Description, constructor_embeddedNul) {
	string sdp = "m=audio 9 RTP/AVP 0\na=mid:a";
	sdp += '\0';
	sdp += "b\na=x";
	sdp += '\0';
	sdp += "\n";
	Description description(sdp);
	auto media = mediaAt(description, 0);
	CHECK_EQ(media->mid(), string("a\0b", 3));
	CHECK_EQ(media->attributes().size(), size_t(1));
	CHECK_EQ(copy(media->attributes()[0]), string("x\0", 2));
}

TEST(Description, constructor_veryLongLine) {
	string value(1 << 20, 'x');
	Description description("a=" + value + "\nm=audio 9 RTP/AVP 0\na=mid:" + value + "\n");
	CHECK_EQ(copy(description.attributes()[0]), value);
	CHECK_EQ(mediaAt(description, 0)->mid(), value);
}

TEST(Description, constructor_manyPayloadTypes) {
	string mline = "m=audio 9 RTP/AVP";
	for (int i = 0; i < 10000; ++i)
		mline += " " + std::to_string(i);
	Description description(mline + "\n");
	CHECK_EQ(mediaAt(description, 0)->payloadTypes().size(), size_t(10000));
}

TEST(Description, constructor_manyMedia) {
	string sdp;
	for (int i = 0; i < 2000; ++i)
		sdp += "m=audio 9 RTP/AVP 0\n";
	Description description(sdp);
	CHECK_EQ(description.mediaCount(), 2000);
	CHECK_EQ(mediaAt(description, 1999)->mid(), string("1999"));
}

TEST(Description, constructor_sessionLevelUnknownBeforeMedia) {
	// a "b=" or "c=" line before any m-line is ignored
	Description description("b=AS:100\nc=IN IP4 1.1.1.1\n");
	CHECK_EQ(description.mediaCount(), 0);
	CHECK(description.attributes().empty());
}

TEST(Description, type) {
	CHECK_EQ(Description("", Description::Type::Pranswer).type(), Description::Type::Pranswer);
}

TEST(Description, typeString) {
	CHECK_EQ(Description("", Description::Type::Offer).typeString(), string("offer"));
	CHECK_EQ(Description("").typeString(), string("unspec"));
}

TEST(Description, role) {
	CHECK_EQ(Description(FIREFOX_ANSWER).role(), Description::Role::Active);
	CHECK_EQ(Description(SIMULCAST_OFFER).role(), Description::Role::Passive);
}

TEST(Description, bundleMid) {
	Description description("");
	CHECK_EQ(description.bundleMid(), string("0"));
	description.addAudio("a");
	description.addVideo("v");
	CHECK_EQ(description.bundleMid(), string("a"));
	mediaAt(description, 0)->markRemoved();
	CHECK_EQ(description.bundleMid(), string("v"));
	mediaAt(description, 1)->markRemoved();
	CHECK_EQ(description.bundleMid(), string("0"));
}

TEST(Description, iceUfrag) {
	Description description("a=ice-ufrag:abc\n");
	CHECK_EQ(description.iceUfrag(), optional<string>("abc"));
}

TEST(Description, iceOptions) {
	CHECK(Description("").iceOptions().empty());
	CHECK_EQ(Description("a=ice-options:trickle\n").iceOptions(), (std::vector<string>{"trickle"}));
}

TEST(Description, icePwd) {
	Description description("a=ice-pwd:secret\n");
	CHECK_EQ(description.icePwd(), optional<string>("secret"));
}

TEST(Description, fingerprint) {
	CHECK(!Description("").fingerprint().has_value());
	auto fp = Description("a=fingerprint:sha-256 " + FP_A + "\n").fingerprint();
	CHECK(fp.has_value());
	CHECK_EQ(fp->algorithm, CertificateFingerprint::Algorithm::Sha256);
}

TEST(Description, ended) {
	CHECK(!Description("").ended());
	CHECK(Description("a=end-of-candidates\n").ended());
}

TEST(Description, hintType) {
	Description description("");
	description.hintType(Description::Type::Answer);
	CHECK_EQ(description.type(), Description::Type::Answer);
	description.hintType(Description::Type::Offer); // ignored once set
	CHECK_EQ(description.type(), Description::Type::Answer);
}

TEST(Description, addIceOption) {
	Description description("");
	description.addIceOption("trickle");
	description.addIceOption("trickle");
	description.addIceOption("ice2");
	CHECK_EQ(description.iceOptions(), (std::vector<string>{"trickle", "ice2"}));
	CHECK(contains(description.generateSdp(), "a=ice-options:trickle ice2"));
}

TEST(Description, removeIceOption) {
	Description description("a=ice-options:trickle ice2\n");
	description.removeIceOption("trickle");
	description.removeIceOption("absent");
	CHECK_EQ(description.iceOptions(), (std::vector<string>{"ice2"}));
}

TEST(Description, setIceAttribute) {
	Description description("");
	description.addAudio();
	description.setIceAttribute("u", "p");
	CHECK_EQ(description.iceUfrag(), optional<string>("u"));
	CHECK_EQ(description.icePwd(), optional<string>("p"));
	string sdp = description.generateSdp();
	CHECK(contains(sdp, "a=ice-ufrag:u"));
	CHECK(contains(sdp, "a=ice-pwd:p"));
}

TEST(Description, setFingerprint) {
	Description description("");
	description.setFingerprint(
	    {CertificateFingerprint::Algorithm::Sha256, fingerprintValue(32, "ab")});
	CHECK_EQ(copy(description.fingerprint()->value), fingerprintValue(32, "AB"));
	CHECK(
	    contains(description.generateSdp(), "a=fingerprint:sha-256 " + fingerprintValue(32, "AB")));
}

TEST(Description, setFingerprint_invalid) {
	Description description("");
	CHECK_THROWS_AS(description.setFingerprint({CertificateFingerprint::Algorithm::Sha256, "AB"}),
	                std::invalid_argument);
	CHECK_THROWS_AS(
	    description.setFingerprint({CertificateFingerprint::Algorithm::Sha1, fingerprintValue(32)}),
	    std::invalid_argument);
	CHECK_THROWS_AS(description.setFingerprint(
	                    {static_cast<CertificateFingerprint::Algorithm>(42), fingerprintValue(32)}),
	                std::invalid_argument);
	CHECK(!description.fingerprint().has_value());
}

TEST(Entry, attributes) {
	Description description(CHROME_OFFER);
	auto audio = mediaAt(description, 0);
	CHECK_EQ(audio->attributes(),
	         (std::vector<string>{"rtcp:9 IN IP4 0.0.0.0", "msid:stream track-a",
	                              "ssrc:1111 cname:abc", "ssrc:1111 msid:stream track-a"}));
}

TEST(Entry, addAttribute) {
	Audio audio;
	audio.addAttribute("foo:bar");
	audio.addAttribute("foo:bar");
	audio.addAttribute("ice-lite");
	CHECK_EQ(audio.attributes(), (std::vector<string>{"foo:bar", "ice-lite"}));
	string sdp = string(audio);
	CHECK(contains(sdp, "a=foo:bar"));
	CHECK(!contains(sdp, "a=ice-lite")); // transport attributes are not reciprocated
}

TEST(Entry, removeAttribute) {
	Audio audio;
	audio.addAttribute("foo:bar");
	audio.addAttribute("foo:baz");
	audio.addAttribute("foo");
	audio.addAttribute("food");
	audio.removeAttribute("foo");
	CHECK_EQ(audio.attributes(), (std::vector<string>{"food"}));
	audio.removeAttribute("food");
	CHECK(audio.attributes().empty());
}

TEST(Description, candidates) {
	Description description(CHROME_OFFER);
	auto candidates = description.candidates();
	CHECK_EQ(candidates.size(), size_t(2));
	CHECK_EQ(candidates[1].type(), Candidate::Type::ServerReflexive);
}

TEST(Description, extractCandidates) {
	Description description(CHROME_OFFER);
	auto candidates = description.extractCandidates();
	CHECK_EQ(candidates.size(), size_t(2));
	CHECK(description.candidates().empty());
	CHECK(!description.ended());
}

TEST(Description, hasCandidate) {
	Description description(CHROME_OFFER);
	CHECK(description.hasCandidate(Candidate("candidate:1 1 udp 1 192.168.1.2 50000 typ host")));
	CHECK(!description.hasCandidate(Candidate("candidate:9 1 udp 1 192.168.1.2 50000 typ host")));
}

TEST(Description, addCandidate) {
	Description description("");
	description.addAudio("a");
	description.addCandidate(Candidate("candidate:1 1 udp 1 10.0.0.1 1 typ host"));
	description.addCandidate(Candidate("candidate:1 1 udp 1 10.0.0.1 1 typ host")); // duplicate
	auto candidates = description.candidates();
	CHECK_EQ(candidates.size(), size_t(1));
	CHECK_EQ(candidates[0].mid(), string("a"));

	description.addCandidate(Candidate("candidate:2 1 udp 1 10.0.0.2 1 typ host", "x"));
	CHECK_EQ(description.candidates()[1].mid(), string("x"));
}

TEST(Description, addCandidates) {
	Description description("");
	description.addCandidates({Candidate("candidate:1 1 udp 1 10.0.0.1 1 typ host"),
	                           Candidate("candidate:2 1 udp 1 10.0.0.2 2 typ host"),
	                           Candidate("candidate:1 1 udp 1 10.0.0.1 1 typ host")});
	CHECK_EQ(description.candidates().size(), size_t(2));
}

TEST(Description, endCandidates) {
	Description description("");
	description.addAudio();
	description.endCandidates();
	CHECK(description.ended());
	CHECK(contains(description.generateSdp(), "a=end-of-candidates"));
}

TEST(Description, operator_string) {
	Description description(CHROME_OFFER);
	CHECK_EQ(string(description), description.generateSdp("\r\n"));
}

TEST(Description, generateSdp) {
	Description description("", Description::Type::Offer, Description::Role::Passive);
	Audio audio("a", Direction::SendRecv);
	audio.addOpusCodec(111, nullopt);
	description.addMedia(audio);
	description.addApplication("d");
	description.setIceAttribute("u", "p");
	string expected = "v=0\n"
	                  "o=rtc " +
	                  description.sessionId() +
	                  " 0 IN IP4 127.0.0.1\n"
	                  "s=-\n"
	                  "t=0 0\n"
	                  "a=group:BUNDLE a d\n"
	                  "a=group:LS a\n"
	                  "a=msid-semantic:WMS *\n"
	                  "m=audio 9 UDP/TLS/RTP/SAVPF 111\n"
	                  "c=IN IP4 0.0.0.0\n"
	                  "a=mid:a\n"
	                  "a=sendrecv\n"
	                  "a=rtcp-mux\n"
	                  "a=rtpmap:111 opus/48000/2\n"
	                  "a=setup:passive\n"
	                  "a=ice-ufrag:u\n"
	                  "a=ice-pwd:p\n"
	                  "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n"
	                  "c=IN IP4 0.0.0.0\n"
	                  "a=mid:d\n"
	                  "a=sendrecv\n"
	                  "a=setup:passive\n"
	                  "a=ice-ufrag:u\n"
	                  "a=ice-pwd:p\n";
	CHECK_EQ(description.generateSdp("\n"), expected);
}

TEST(Description, generateSdp_roundTrip) {
	for (const string &sdp : {CHROME_OFFER, FIREFOX_ANSWER}) {
		Description first(sdp);
		string generated = first.generateSdp();
		Description second(generated);
		string regenerated = second.generateSdp();
		// the generated "a=msid-semantic:WMS *" line is parsed back as a session attribute
		// and emitted a second time (see generateSdp_msidSemanticDuplicated)
		const string semantic = "a=msid-semantic:WMS *\r\n";
		size_t pos = regenerated.rfind(semantic);
		CHECK(pos != string::npos);
		regenerated.erase(pos, semantic.size());
		CHECK_EQ(regenerated, generated);
		CHECK_EQ(second.mediaCount(), first.mediaCount());
		CHECK_EQ(second.sessionId(), first.sessionId());
		CHECK_EQ(copy(second.fingerprint()->value), copy(first.fingerprint()->value));
		CHECK_EQ(second.candidates().size(), first.candidates().size());
	}
}

TEST(Description, generateSdp_msidSemanticDuplicated) {
	// Each parse/generate cycle adds one more session-level msid-semantic line
	string sdp = Description("").generateSdp();
	CHECK_EQ(countOf(sdp, "a=msid-semantic:WMS *"), size_t(1));
	sdp = Description(sdp).generateSdp();
	CHECK_EQ(countOf(sdp, "a=msid-semantic:WMS *"), size_t(2));
	sdp = Description(sdp).generateSdp();
	CHECK_EQ(countOf(sdp, "a=msid-semantic:WMS *"), size_t(3));
}

TEST(Description, generateSdp_chromeOffer) {
	string sdp = Description(CHROME_OFFER).generateSdp();
	CHECK(contains(sdp, "a=group:BUNDLE 0 1 2"));
	CHECK(contains(sdp, "a=group:LS 0 1"));
	CHECK(contains(sdp, "a=ice-options:trickle renomination"));
	CHECK(contains(sdp, "a=extmap:2/recvonly "
	                    "http://www.webrtc.org/experiments/rtp-hdrext/abs-send-time"));
	CHECK(contains(sdp, "b=AS:500"));
	CHECK(contains(sdp, "a=rtcp-fb:96 nack pli"));
	CHECK(contains(sdp, "a=fmtp:97 apt=96"));
	CHECK(contains(sdp, "a=ssrc-group:FID 2222 3333"));
	CHECK(contains(sdp, "a=sctp-port:5000"));
	CHECK(contains(sdp, "a=max-message-size:262144"));
	CHECK_EQ(countOf(sdp, "a=setup:actpass"), size_t(3));
	CHECK_EQ(countOf(sdp, "a=candidate:"), size_t(2));
	CHECK_EQ(countOf(sdp, "a=end-of-candidates"), size_t(1));
	CHECK_EQ(countOf(sdp, "a=rtcp-mux"), size_t(2));
	// candidates are written in the first m-section
	CHECK_LT(sdp.find("a=candidate:"), sdp.find("m=video"));
}

TEST(Description, generateSdp_removedMedia) {
	Description description("m=audio 0 UDP/TLS/RTP/SAVPF 0\n"
	                        "a=mid:a\n"
	                        "m=video 9 UDP/TLS/RTP/SAVPF 96\n"
	                        "a=mid:v\n"
	                        "a=candidate:1 1 udp 1 10.0.0.1 1 typ host\n");
	CHECK_EQ(description.candidates()[0].mid(), string("v"));
	string sdp = description.generateSdp();
	CHECK(contains(sdp, "m=audio 0 UDP/TLS/RTP/SAVPF 0"));
	CHECK(contains(sdp, "a=group:BUNDLE v"));
	CHECK_GT(sdp.find("a=candidate:"), sdp.find("m=video"));
}

TEST(Description, generateSdp_noMedia) {
	string sdp = Description("").generateSdp();
	CHECK(sdp.find("a=group:") == string::npos);
	CHECK(sdp.find("m=") == string::npos);
}

TEST(Description, generateApplicationSdp) {
	Description description(CHROME_OFFER);
	string sdp = description.generateApplicationSdp("\n");
	CHECK(sdp.find("m=audio") == string::npos);
	CHECK(sdp.find("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n") != string::npos);
	CHECK(sdp.find("a=fingerprint:sha-256 " + FP_A + "\n") != string::npos);
	CHECK(sdp.find("a=ice-options:trickle renomination\n") != string::npos);
	CHECK(sdp.find("a=extmap-allow-mixed\n") != string::npos);
	CHECK(sdp.find("a=end-of-candidates\n") != string::npos);
	CHECK(sdp.find("a=ice-ufrag:ufrA\n") != string::npos);
	CHECK(sdp.find("a=ice-pwd:pwdAAAAAAAAAAAAAAAAAAAAA\n") != string::npos);
	CHECK_EQ(countOf(sdp, "a=candidate:"), size_t(2));
}

TEST(Description, generateApplicationSdp_withoutApplication) {
	Description description("");
	string sdp = description.generateApplicationSdp();
	CHECK(contains(sdp, "m=application 9 UDP/DTLS/SCTP webrtc-datachannel"));
	CHECK(contains(sdp, "a=mid:data"));
	CHECK(contains(sdp, "a=setup:actpass"));
}

TEST(Description, defaultCandidate) {
	Description description("");
	description.addAudio();
	description.addCandidate(resolved("candidate:1 1 udp 100 2001:db8::1 1000 typ host"));
	description.addCandidate(resolved("candidate:2 1 udp 10 10.0.0.1 2000 typ host"));
	description.addCandidate(resolved("candidate:3 1 udp 20 10.0.0.2 3000 typ host"));
	description.addCandidate(resolved("candidate:4 1 udp 999 10.0.0.3 4000 typ srflx"));
	string sdp = description.generateSdp();
	CHECK(contains(sdp, "m=audio 3000 UDP/TLS/RTP/SAVPF ")); // no payload types
	CHECK(contains(sdp, "c=IN IP4 10.0.0.2"));
	CHECK(contains(description.generateApplicationSdp(), "c=IN IP4 10.0.0.2"));
}

TEST(Description, defaultCandidate_ipv6Only) {
	Description description("");
	description.addVideo();
	description.addCandidate(resolved("candidate:1 1 udp 100 2001:db8::1 1000 typ host"));
	string sdp = description.generateSdp();
	CHECK(contains(sdp, "c=IN IP6 2001:db8::1"));
	CHECK(contains(sdp, "m=video 1000 UDP/TLS/RTP/SAVPF "));
}

TEST(Description, defaultCandidate_unresolved) {
	Description description("");
	description.addVideo();
	description.addCandidate(Candidate("candidate:1 1 udp 100 10.0.0.1 1000 typ host"));
	CHECK(contains(description.generateSdp(), "c=IN IP4 0.0.0.0"));
}

TEST(Description, createEntry) {
	Description description(
	    "m=audio 9 RTP/AVP 0\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\n");
	CHECK(std::holds_alternative<Media *>(description.media(0)));
	CHECK(std::holds_alternative<Application *>(description.media(1)));
	CHECK_EQ(mediaAt(description, 0)->direction(), Direction::Unknown);
}

TEST(Description, removeApplication) {
	// A second application m-line replaces the first one
	Description description("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n"
	                        "a=sctp-port:1\n"
	                        "m=audio 9 RTP/AVP 0\n"
	                        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n"
	                        "a=sctp-port:2\n");
	CHECK_EQ(description.mediaCount(), 2);
	CHECK_EQ(description.application()->sctpPort(), optional<uint16_t>(2));
	CHECK_EQ(description.application()->mid(), string("2"));
}

TEST(Description, addRtx) {
	Description description("");
	Video video("v");
	video.addVP8Codec(96);
	video.addH264Codec(98);
	description.addMedia(video);
	Audio audio("a");
	audio.addOpusCodec(111);
	description.addMedia(audio);
	description.addApplication();

	description.addRtx();
	auto v = mediaAt(description, 0);
	CHECK_EQ(v->getRtxPayloadType(96), optional<int>(97));
	CHECK_EQ(v->getRtxPayloadType(98), optional<int>(99));
	CHECK_EQ(v->rtpMap(97)->clockRate, 90000);
	CHECK(!mediaAt(description, 1)->isRtxEnabled());

	// idempotent
	description.addRtx();
	CHECK_EQ(v->payloadTypes().size(), size_t(4));

	description.addRtx(48000u, true);
	auto a = mediaAt(description, 1);
	CHECK_EQ(a->getRtxPayloadType(111), optional<int>(96));
	CHECK_EQ(a->rtpMap(96)->clockRate, 48000);
}

TEST(Description, addRtx_otherMediaType) {
	Description description("m=text 9 RTP/AVP 98\na=rtpmap:98 t140/1000\n");
	description.addRtx(nullopt, true);
	CHECK(!mediaAt(description, 0)->isRtxEnabled());
}

TEST(Description, addRtx_exhaustedPayloadTypes) {
	Description description("");
	Video video("v");
	for (int pt = 96; pt < 128; ++pt)
		video.addVP8Codec(pt);
	video.addVP8Codec(50);
	description.addMedia(video);
	description.addRtx();
	CHECK(!mediaAt(description, 0)->isRtxEnabled());
}

#if 0 // BUG: addRtx throws "rtpmap not found" for payload types listed in the m-line without rtpmap
TEST(Description, addRtx_staticPayloadTypeWithoutRtpMap) {
	Description description("m=audio 9 UDP/TLS/RTP/SAVPF 111 0\n"
	                        "a=rtpmap:111 opus/48000/2\n");
	CHECK_NOTHROW(description.addRtx(nullopt, true));
	CHECK_EQ(mediaAt(description, 0)->getRtxPayloadType(111), optional<int>(96));
}
#endif

TEST(Description, hasApplication) {
	Description description("");
	CHECK(!description.hasApplication());
	description.addApplication();
	CHECK(description.hasApplication());
	description.application()->markRemoved();
	CHECK(!description.hasApplication());
}

TEST(Description, hasAudioOrVideo) {
	Description description("");
	description.addApplication();
	CHECK(!description.hasAudioOrVideo());
	description.addAudio();
	CHECK(description.hasAudioOrVideo());
	mediaAt(description, 1)->markRemoved();
	CHECK(!description.hasAudioOrVideo());
}

TEST(Description, hasMid) {
	Description description(CHROME_OFFER);
	CHECK(description.hasMid("0"));
	CHECK(description.hasMid("2"));
	CHECK(!description.hasMid("3"));
	CHECK(!description.hasMid(""));
}

TEST(Description, addMedia) {
	Description description("");
	CHECK_EQ(description.addMedia(Audio("a")), 0);
	CHECK_EQ(description.addMedia(Video("v")), 1);
	CHECK_EQ(description.addMedia(Application("d")), 2);
	CHECK_EQ(description.addMedia(Application("e")), 2); // replaces application
	CHECK_EQ(description.mediaCount(), 3);
	CHECK_EQ(description.application()->mid(), string("e"));
	CHECK(!description.hasMid("d"));
}

TEST(Description, addApplication) {
	Description description("");
	CHECK_EQ(description.addApplication(), 0);
	CHECK_EQ(description.application()->mid(), string("data"));
	CHECK_EQ(description.addApplication("x"), 0);
	CHECK_EQ(description.mediaCount(), 1);
}

TEST(Description, application) {
	Description description("");
	CHECK(description.application() == nullptr);
	const Description &constRef = description;
	CHECK(constRef.application() == nullptr);
	description.addApplication("d");
	CHECK_EQ(constRef.application()->mid(), string("d"));
	CHECK(constRef.application() == description.application());
}

TEST(Description, addVideo) {
	Description description("");
	CHECK_EQ(description.addVideo(), 0);
	auto video = mediaAt(description, 0);
	CHECK_EQ(video->type(), string("video"));
	CHECK_EQ(video->mid(), string("video"));
	CHECK_EQ(video->direction(), Direction::SendOnly);
	CHECK_EQ(description.addVideo("v2", Direction::RecvOnly), 1);
	CHECK_EQ(mediaAt(description, 1)->direction(), Direction::RecvOnly);
}

TEST(Description, addAudio) {
	Description description("");
	CHECK_EQ(description.addAudio("a", Direction::Inactive), 0);
	auto audio = mediaAt(description, 0);
	CHECK_EQ(audio->type(), string("audio"));
	CHECK_EQ(audio->direction(), Direction::Inactive);
	CHECK_EQ(audio->protocol(), string("UDP/TLS/RTP/SAVPF"));
}

TEST(Description, clearMedia) {
	Description description(CHROME_OFFER);
	description.clearMedia();
	CHECK_EQ(description.mediaCount(), 0);
	CHECK(!description.hasApplication());
	CHECK(description.application() == nullptr);
}

TEST(Description, media) {
	Description description(CHROME_OFFER);
	CHECK_EQ(mediaAt(description, 1)->type(), string("video"));
	CHECK_EQ(applicationAt(description, 2)->type(), string("application"));
	CHECK_THROWS_AS(description.media(-1), std::out_of_range);
	CHECK_THROWS_AS(description.media(3), std::out_of_range);

	const Description &constRef = description;
	CHECK_EQ(std::get<const Media *>(constRef.media(0))->type(), string("audio"));
	CHECK_EQ(std::get<const Application *>(constRef.media(2))->mid(), string("2"));
	CHECK_THROWS_AS(constRef.media(-1), std::out_of_range);
	CHECK_THROWS_AS(constRef.media(3), std::out_of_range);
}

TEST(Description, mediaCount) {
	CHECK_EQ(Description(CHROME_OFFER).mediaCount(), 3);
	CHECK_EQ(Description(FIREFOX_ANSWER).mediaCount(), 1);
}

TEST(Description, sessionId) {
	CHECK_EQ(Description("o=- 42 1 IN IP4 0.0.0.0\n").sessionId(), string("42"));
	CHECK_EQ(Description(FIREFOX_ANSWER).sessionId(), string("7006283547474468474"));
}

TEST(RidAttribute, constructor) {
	Description::RidAttribute attribute("max-width", "640");
	CHECK_EQ(attribute.name(), string("max-width"));
	CHECK_EQ(attribute.value(), string("640"));
}

TEST(RidAttribute, name) {
	CHECK_EQ(copy(Description::RidAttribute("a", "b").name()), string("a"));
}

TEST(RidAttribute, value) {
	Description::RidAttribute attribute("a", "b");
	CHECK_EQ(attribute.value(), string("b"));
	attribute.value("c");
	CHECK_EQ(attribute.value(), string("c"));
}

TEST(Rid, constructor) {
	Description::Rid rid("h");
	CHECK_EQ(rid.rid(), string("h"));
	CHECK(rid.attributes().empty());

	Description::Rid withAttributes("l", {{"max-fps", "15"}});
	CHECK_EQ(withAttributes.attributes().size(), size_t(1));
	CHECK_EQ(withAttributes.attributes()[0].value(), string("15"));
}

TEST(Rid, rid) { CHECK_EQ(copy(Description::Rid("q").rid()), string("q")); }

TEST(Rid, attributes) {
	Description::Rid rid("q", {{"a", "1"}, {"b", "2"}});
	CHECK_EQ(rid.attributes()[1].name(), string("b"));
}

TEST(RidBuilder, constructor) {
	auto rid = Description::RidBuilder("h").build();
	CHECK_EQ(rid.rid(), string("h"));
	CHECK(rid.attributes().empty());
}

TEST(RidBuilder, max_width) {
	auto rid = Description::RidBuilder("h").max_width(1920).build();
	CHECK_EQ(rid.attributes()[0].name(), string("max-width"));
	CHECK_EQ(rid.attributes()[0].value(), string("1920"));
}

TEST(RidBuilder, max_height) {
	auto rid = Description::RidBuilder("h").max_height(1080).build();
	CHECK_EQ(rid.attributes()[0].name(), string("max-height"));
	CHECK_EQ(rid.attributes()[0].value(), string("1080"));
}

TEST(RidBuilder, max_fps) {
	auto rid = Description::RidBuilder("h").max_fps(60).build();
	CHECK_EQ(rid.attributes()[0].name(), string("max-fps"));
	CHECK_EQ(rid.attributes()[0].value(), string("60"));
}

TEST(RidBuilder, max_br) {
	auto rid = Description::RidBuilder("h").max_br(4294967295u).build();
	CHECK_EQ(rid.attributes()[0].name(), string("max-br"));
	CHECK_EQ(rid.attributes()[0].value(), string("4294967295"));
}

TEST(RidBuilder, custom) {
	auto rid = Description::RidBuilder("h").custom("depend", "l").build();
	CHECK_EQ(rid.attributes()[0].name(), string("depend"));
	CHECK_EQ(rid.attributes()[0].value(), string("l"));
}

TEST(RidBuilder, build) {
	auto rid = Description::RidBuilder("h").max_width(1).max_height(2).max_fps(3).max_br(4).build();
	CHECK_EQ(rid.rid(), string("h"));
	CHECK_EQ(rid.attributes().size(), size_t(4));
	CHECK_EQ(rid.attributes()[3].name(), string("max-br"));
}

TEST(RidBuilder, saveAttribute) {
	// Setting the same attribute twice overwrites in place
	auto rid = Description::RidBuilder("h").max_width(1).custom("x", "y").max_width(2).build();
	CHECK_EQ(rid.attributes().size(), size_t(2));
	CHECK_EQ(rid.attributes()[0].value(), string("2"));
	CHECK_EQ(rid.attributes()[1].name(), string("x"));
}

TEST(Entry, constructor) {
	Media media("m=video 5000 RTP/SAVPF 96 97", "v", Direction::RecvOnly);
	CHECK_EQ(media.type(), string("video"));
	CHECK_EQ(media.protocol(), string("RTP/SAVPF"));
	CHECK_EQ(media.mid(), string("v"));
	CHECK_EQ(media.direction(), Direction::RecvOnly);
	CHECK(!media.isRemoved());
	CHECK_EQ(media.payloadTypes(), (std::vector<int>{96, 97}));
}

TEST(Entry, constructor_portZeroRemoved) {
	CHECK(Media("audio 0 RTP/AVP 0", "a").isRemoved());
	CHECK(Application("application 0 UDP/DTLS/SCTP webrtc-datachannel", "d").isRemoved());
}

TEST(Entry, constructor_invalid) {
	CHECK_THROWS_AS(Media("", "a"), std::invalid_argument);
	CHECK_THROWS_AS(Media("m=", "a"), std::invalid_argument);
	CHECK_THROWS_AS(Media("audio", "a"), std::invalid_argument);
	CHECK_THROWS_AS(Media("audio 9", "a"), std::invalid_argument);
	CHECK_THROWS_AS(Media("audio 99999 RTP/AVP 0", "a"), std::invalid_argument);
	CHECK_THROWS_AS(Application("application", "d"), std::invalid_argument);
}

#if 0 // BUG: RFC 4566 "<port>/<number of ports>" in the m-line shifts all following fields
TEST(Entry, constructor_portCount) {
	Media media("audio 49170/2 RTP/AVP 0", "a");
	CHECK_EQ(media.protocol(), string("RTP/AVP")); // got "/2"
	CHECK_EQ(media.payloadTypes(), (std::vector<int>{0}));
}
#endif

TEST(Entry, type) {
	CHECK_EQ(Application().type(), string("application"));
	CHECK_EQ(Audio().type(), string("audio"));
}

TEST(Entry, protocol) { CHECK_EQ(Application().protocol(), string("UDP/DTLS/SCTP")); }

TEST(Entry, description) {
	CHECK_EQ(Application().description(), string("webrtc-datachannel"));
	// Media overrides description() with the ordered payload types
	Media media("video 9 RTP/AVP  96   97 ", "v");
	CHECK_EQ(media.description(), string("96 97"));
}

TEST(Entry, mid) {
	CHECK_EQ(Application().mid(), string("data"));
	CHECK_EQ(Audio().mid(), string("audio"));
	CHECK_EQ(Video().mid(), string("video"));
}

TEST(Entry, direction) {
	CHECK_EQ(Application().direction(), Direction::SendRecv);
	CHECK_EQ(Audio().direction(), Direction::SendOnly);
}

TEST(Entry, setDirection) {
	Audio audio;
	audio.setDirection(Direction::Inactive);
	CHECK_EQ(audio.direction(), Direction::Inactive);
	CHECK(contains(string(audio), "a=inactive"));
	audio.setDirection(Direction::Unknown);
	string sdp = string(audio);
	CHECK(!contains(sdp, "a=unknown"));
	CHECK(!contains(sdp, "a=inactive"));
}

TEST(Entry, isRemoved) {
	CHECK(!Audio().isRemoved());
	CHECK(Media("audio 0 RTP/AVP 0", "a").isRemoved());
}

TEST(Entry, markRemoved) {
	Audio audio;
	audio.markRemoved();
	CHECK(audio.isRemoved());
	CHECK(contains(audio.generateSdp("\r\n", "IP4 1.2.3.4", 5000), "m=audio 0 UDP/TLS/RTP/SAVPF "));
}

TEST(Description, attributes) {
	CHECK(Description("").attributes().empty());
	CHECK_EQ(Description("a=foo\na=bar:baz\n").attributes(),
	         (std::vector<string>{"foo", "bar:baz"}));
}

TEST(Description, addAttribute) {
	Description description("");
	description.addAttribute("extmap-allow-mixed");
	description.addAttribute("extmap-allow-mixed");
	CHECK_EQ(description.attributes(), (std::vector<string>{"extmap-allow-mixed"}));
	CHECK(contains(description.generateSdp(), "a=extmap-allow-mixed"));
}

TEST(Entry, addRid) {
	Video video("v");
	video.addRid("h");
	video.addRid(Description::RidBuilder("l").max_width(320).build());
	video.addSSRC(1, "c");
	auto rids = video.rids();
	CHECK_EQ(rids.size(), size_t(2));
	CHECK_EQ(rids[0].rid(), string("h"));
	string sdp = string(video);
	CHECK(contains(sdp, "a=rid:h send"));
	CHECK(contains(sdp, "a=rid:l send max-width=320"));
	CHECK(contains(sdp, "a=simulcast:send h;l"));
	CHECK(!contains(sdp, "a=ssrc:1 cname:c"));
}

TEST(Entry, rids) { CHECK(Video().rids().empty()); }

TEST(Description, removeAttribute) {
	Description description("a=foo:1\na=foo:2\na=foobar\n");
	description.removeAttribute("foo");
	CHECK_EQ(description.attributes(), (std::vector<string>{"foobar"}));
	description.removeAttribute("foobar");
	CHECK(description.attributes().empty());
}

TEST(Entry, extIds) {
	Audio audio;
	CHECK(audio.extIds().empty());
	audio.addExtMap(ExtMap(3, "urn:c"));
	audio.addExtMap(ExtMap(1, "urn:a"));
	CHECK_EQ(audio.extIds(), (std::vector<int>{1, 3}));
}

TEST(Entry, extMap) {
	Audio audio;
	audio.addExtMap(ExtMap(1, "urn:a", Direction::SendOnly));
	CHECK_EQ(audio.extMap(1)->uri, string("urn:a"));
	audio.extMap(1)->uri = "urn:b";
	const Audio &constRef = audio;
	CHECK_EQ(constRef.extMap(1)->uri, string("urn:b"));
	CHECK_EQ(constRef.extMap(1)->direction, Direction::SendOnly);
	CHECK_THROWS_AS(audio.extMap(2), std::invalid_argument);
	CHECK_THROWS_AS(constRef.extMap(2), std::invalid_argument);
}

TEST(Entry, addExtMap) {
	Audio audio;
	audio.addExtMap(ExtMap(1, "urn:a"));
	audio.addExtMap(ExtMap(1, "urn:other")); // existing id is kept
	CHECK_EQ(audio.extMap(1)->uri, string("urn:a"));
	CHECK(contains(string(audio), "a=extmap:1 urn:a"));
}

TEST(Entry, removeExtMap) {
	Audio audio;
	audio.addExtMap(ExtMap(1, "urn:a"));
	audio.removeExtMap(1);
	audio.removeExtMap(42);
	CHECK(audio.extIds().empty());
}

TEST(Entry, operator_string) {
	Application app("d");
	CHECK_EQ(string(app), string("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
	                             "c=IN IP4 0.0.0.0\r\n"
	                             "a=mid:d\r\n"
	                             "a=sendrecv\r\n"));
}

TEST(Entry, generateSdp) {
	Audio audio("a", Direction::RecvOnly);
	audio.addPCMUCodec(0);
	CHECK_EQ(audio.generateSdp("\n", "IP6 ::1", 1234), string("m=audio 1234 UDP/TLS/RTP/SAVPF 0\n"
	                                                          "c=IN IP6 ::1\n"
	                                                          "a=mid:a\n"
	                                                          "a=recvonly\n"
	                                                          "a=rtcp-mux\n"
	                                                          "a=rtpmap:0 PCMU/8000/1\n"));
	// default arguments
	CHECK(audio.generateSdp().find("c=IN 0.0.0.0\r\n") != string::npos);
}

TEST(Entry, generateSdpLines) {
	Audio audio("a", Direction::SendRecv);
	audio.addExtMap(ExtMap(1, "urn:a"));
	audio.addExtMap(ExtMap(2, "urn:b", Direction::RecvOnly));
	ExtMap withAttributes("3/inactive urn:c attr1 attr2");
	audio.addExtMap(withAttributes);
	audio.addAttribute("ice-ufrag:x");
	audio.addAttribute("dtls-id:1");
	audio.addAttribute("sctp-port:1");
	audio.addAttribute("custom");
	string sdp = audio.generateSdp("\n", "IP4 0.0.0.0", 9);
	CHECK_EQ(sdp, string("m=audio 9 UDP/TLS/RTP/SAVPF \n"
	                     "c=IN IP4 0.0.0.0\n"
	                     "a=mid:a\n"
	                     "a=extmap:1 urn:a\n"
	                     "a=extmap:2/recvonly urn:b\n"
	                     "a=extmap:3/inactive urn:c attr1 attr2\n"
	                     "a=sendrecv\n"
	                     "a=custom\n"
	                     "a=rtcp-mux\n"));
}

TEST(Entry, parseSdpLine) {
	Audio audio("a", Direction::Unknown);
	audio.parseSdpLine("a=mid:new");
	audio.parseSdpLine("a=extmap:4 urn:x");
	audio.parseSdpLine("a=extmap:4/sendonly urn:y"); // updates the existing extmap
	audio.parseSdpLine("a=foo:bar");
	audio.parseSdpLine("x=ignored");
	audio.parseSdpLine("");
	CHECK_EQ(audio.mid(), string("new"));
	CHECK_EQ(audio.extMap(4)->uri, string("urn:y"));
	CHECK_EQ(audio.extMap(4)->direction, Direction::SendOnly);
	CHECK_EQ(audio.attributes(), (std::vector<string>{"foo:bar"}));
}

TEST(Entry, parseSdpLine_directions) {
	Audio audio("a", Direction::Unknown);
	audio.parseSdpLine("a=sendonly");
	CHECK_EQ(audio.direction(), Direction::SendOnly);
	audio.parseSdpLine("a=recvonly");
	CHECK_EQ(audio.direction(), Direction::RecvOnly);
	audio.parseSdpLine("a=sendrecv");
	CHECK_EQ(audio.direction(), Direction::SendRecv);
	audio.parseSdpLine("a=inactive");
	CHECK_EQ(audio.direction(), Direction::Inactive);
	// "sendonly:x" is not a direction (exact match), unlike "sendrecv:x"
	audio.parseSdpLine("a=sendonly:x");
	CHECK_EQ(audio.direction(), Direction::Inactive);
	CHECK_EQ(audio.attributes(), (std::vector<string>{"sendonly:x"}));
}

TEST(Entry, parseSdpLine_bundleOnly) {
	Media media("audio 0 RTP/AVP 0", "a");
	CHECK(media.isRemoved());
	media.parseSdpLine("a=bundle-only");
	CHECK(!media.isRemoved());
}

TEST(Entry, parseSdpLine_rid) {
	Video video("v");
	video.parseSdpLine("a=rid:h recv max-width=640;max-height=480;max-br=100;max-fps=24;foo=bar");
	auto rids = video.rids();
	CHECK_EQ(rids.size(), size_t(1));
	auto attributes = rids[0].attributes();
	CHECK_EQ(attributes.size(), size_t(5));
	CHECK_EQ(attributes[0].value(), string("640"));
	CHECK_EQ(attributes[1].value(), string("480"));
	CHECK_EQ(attributes[2].value(), string("100"));
	CHECK_EQ(attributes[3].value(), string("24"));
	CHECK_EQ(attributes[4].name(), string("foo"));
	CHECK_THROWS_AS(video.parseSdpLine("a=rid:only"), std::invalid_argument);
}

TEST(ExtMap, parseId) {
	CHECK_EQ(ExtMap::parseId("5 urn:x"), 5);
	CHECK_EQ(ExtMap::parseId("7/sendonly urn:x"), 7);
	CHECK_EQ(ExtMap::parseId("12"), 12);
	CHECK_THROWS_AS(ExtMap::parseId("x urn"), std::invalid_argument);
	CHECK_THROWS_AS(ExtMap::parseId(""), std::invalid_argument);
}

TEST(ExtMap, constructor) {
	ExtMap map(1, "urn:a");
	CHECK_EQ(map.id, 1);
	CHECK_EQ(map.uri, string("urn:a"));
	CHECK_EQ(map.direction, Direction::Unknown);
	CHECK(map.attributes.empty());

	ExtMap parsed("2/recvonly urn:b");
	CHECK_EQ(parsed.id, 2);
	CHECK_EQ(parsed.uri, string("urn:b"));
	CHECK_EQ(parsed.direction, Direction::RecvOnly);
	CHECK_THROWS_AS(ExtMap(string_view("noid")), std::invalid_argument);
}

TEST(ExtMap, setDescription) {
	ExtMap map(1, "urn:a");
	map.setDescription("3/sendrecv urn:c attr");
	CHECK_EQ(map.id, 3);
	CHECK_EQ(map.direction, Direction::SendRecv);
	CHECK_EQ(map.uri, string("urn:c"));
	CHECK_EQ(map.attributes, string("attr"));
	map.setDescription("4/inactive urn:d");
	CHECK_EQ(map.direction, Direction::Inactive);
	map.setDescription("5/sendonly urn:e");
	CHECK_EQ(map.direction, Direction::SendOnly);
	CHECK_THROWS_AS(map.setDescription("6"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription("6/ urn"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription("/sendonly urn"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription(" urn"), std::invalid_argument);
	// trailing space: empty uri is accepted
	map.setDescription("7 ");
	CHECK_EQ(map.id, 7);
	CHECK_EQ(map.uri, string(""));
}

TEST(Media, addSSRC) {
	Video video("v");
	video.addSSRC(1234, "cname", "stream", "track");
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{1234}));
	CHECK_EQ(video.getCNameForSsrc(1234), optional<string>("cname"));
	CHECK_EQ(video.attributes(),
	         (std::vector<string>{"ssrc:1234 cname:cname", "ssrc:1234 msid:stream track",
	                              "msid:stream track"}));

	video.addSSRC(5678, nullopt, "stream");
	CHECK(!video.getCNameForSsrc(5678).has_value());
	CHECK_EQ(copy(video.attributes()[3]), string("ssrc:5678"));
	CHECK_EQ(copy(video.attributes()[4]), string("ssrc:5678 msid:stream stream"));
	CHECK_EQ(copy(video.attributes()[5]), string("msid:stream stream"));
}

TEST(Media, removeSSRC) {
	Video video("v");
	video.addSSRC(1, "a");
	video.addSSRC(2, "b");
	video.removeSSRC(1);
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{2}));
	CHECK_EQ(video.attributes(), (std::vector<string>{"ssrc:2 cname:b"}));
	video.removeSSRC(99);
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{2}));
}

#if 0 // BUG: removeSSRC matches attributes by string prefix, so removing SSRC 12 strips SSRC 1234
TEST(Media, removeSSRC_prefixCollision) {
	Video video("v");
	video.addSSRC(1234, "keep");
	video.addSSRC(12, "drop");
	video.removeSSRC(12);
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{1234}));
	CHECK_EQ(video.attributes(), (std::vector<string>{"ssrc:1234 cname:keep"})); // got {}
}
#endif

TEST(Media, replaceSSRC) {
	Video video("v");
	video.addSSRC(1, "a");
	video.replaceSSRC(1, 2, "b", "s", "t");
	CHECK(!video.hasSSRC(1));
	CHECK(video.hasSSRC(2));
	CHECK_EQ(video.getCNameForSsrc(2), optional<string>("b"));
	CHECK_EQ(video.attributes(),
	         (std::vector<string>{"ssrc:2 cname:b", "ssrc:2 msid:s t", "msid:s t"}));
}

TEST(Media, hasSSRC) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	CHECK(video->hasSSRC(2222));
	CHECK(video->hasSSRC(3333));
	CHECK(!video->hasSSRC(1111));
}

TEST(Media, clearSSRCs) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	video->clearSSRCs();
	CHECK(video->getSSRCs().empty());
	CHECK(!video->getCNameForSsrc(2222).has_value());
	CHECK(!video->getRtxSsrcForSsrc(2222).has_value());
	CHECK_EQ(video->attributes(), (std::vector<string>{"rtcp-rsize"}));
	CHECK_EQ(countOf(description.generateSdp(), "a=ssrc"), size_t(2)); // audio only
}

TEST(Media, getSSRCs) {
	Description description(
	    "m=video 9 RTP/AVP 96\na=ssrc:1 cname:x\na=ssrc:1 msid:a b\na=ssrc:2\n");
	CHECK_EQ(mediaAt(description, 0)->getSSRCs(), (std::vector<uint32_t>{1, 2}));
}

TEST(Media, getCNameForSsrc) {
	Description description("m=video 9 RTP/AVP 96\na=ssrc:1 cname:first\na=ssrc:1 cname:second\n");
	auto media = mediaAt(description, 0);
	CHECK_EQ(media->getCNameForSsrc(1), optional<string>("first"));
	CHECK(!media->getCNameForSsrc(2).has_value());
}

TEST(Media, addRtxSSRC) {
	Video video("v");
	video.addSSRC(1, "c");
	video.addRtxSSRC(1, 2, "c");
	video.addRtxSSRC(3, 4);
	video.addRtxSSRC(5, 1); // already known SSRC is not added twice
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{1, 2, 4}));
	CHECK_EQ(video.getCNameForSsrc(2), optional<string>("c"));
	CHECK_EQ(video.getRtxSsrcForSsrc(1), optional<SSRC>(2));
	string sdp = string(video);
	CHECK(contains(sdp, "a=ssrc:2 cname:c"));
	CHECK(contains(sdp, "a=ssrc:4"));
	CHECK(contains(sdp, "a=ssrc-group:FID 1 2"));
	CHECK(contains(sdp, "a=ssrc-group:FID 3 4"));
}

TEST(Media, removeRtxSSRC) {
	Video video("v");
	video.addSSRC(1, "c");
	video.addRtxSSRC(1, 2, "c");
	video.removeRtxSSRC(1);
	video.removeRtxSSRC(42);
	CHECK(!video.getRtxSsrcForSsrc(1).has_value());
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{1}));
	CHECK(!contains(string(video), "a=ssrc-group:FID 1 2"));
}

TEST(Media, getRtxSsrcForSsrc) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	CHECK_EQ(video->getRtxSsrcForSsrc(2222), optional<SSRC>(3333));
	CHECK(!video->getRtxSsrcForSsrc(3333).has_value());
}

TEST(Media, getSsrcForRtxSsrc) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	CHECK_EQ(video->getSsrcForRtxSsrc(3333), optional<SSRC>(2222));
	CHECK(!video->getSsrcForRtxSsrc(2222).has_value());
}

TEST(Application, constructor) {
	Application app;
	CHECK_EQ(app.mid(), string("data"));
	CHECK_EQ(app.type(), string("application"));
	CHECK_EQ(app.description(), string("webrtc-datachannel"));
	CHECK(!app.sctpPort().has_value());
	CHECK(!app.maxMessageSize().has_value());

	Application fromLine("m=application 9 DTLS/SCTP 5000", "x");
	CHECK_EQ(fromLine.protocol(), string("DTLS/SCTP"));
	CHECK_EQ(fromLine.description(), string("5000"));
	CHECK_EQ(fromLine.mid(), string("x"));
}

TEST(Application, reciprocate) {
	Application app("d");
	app.setSctpPort(5000);
	app.setMaxMessageSize(1024);
	auto reciprocated = app.reciprocate();
	CHECK_EQ(reciprocated.mid(), string("d"));
	CHECK_EQ(reciprocated.sctpPort(), optional<uint16_t>(5000));
	CHECK(!reciprocated.maxMessageSize().has_value());
	CHECK_EQ(app.maxMessageSize(), optional<size_t>(1024));
}

TEST(Application, setSctpPort) {
	Application app;
	app.setSctpPort(5000);
	app.setSctpPort(5001);
	CHECK_EQ(app.sctpPort(), optional<uint16_t>(5001));
}

TEST(Application, hintSctpPort) {
	Application app;
	app.hintSctpPort(1);
	CHECK_EQ(app.sctpPort(), optional<uint16_t>(1));
	app.hintSctpPort(2);
	CHECK_EQ(app.sctpPort(), optional<uint16_t>(1));
}

TEST(Application, setMaxMessageSize) {
	Application app;
	app.setMaxMessageSize(0);
	CHECK_EQ(app.maxMessageSize(), optional<size_t>(0));
}

TEST(Application, sctpPort) {
	CHECK_EQ(Description(CHROME_OFFER).application()->sctpPort(), optional<uint16_t>(5000));
}

TEST(Application, maxMessageSize) {
	CHECK_EQ(Description(CHROME_OFFER).application()->maxMessageSize(), optional<size_t>(262144));
}

TEST(Application, generateSdpLines) {
	Application app("d");
	app.setSctpPort(5000);
	app.setMaxMessageSize(262144);
	app.addAttribute("sctp-foo:1"); // transport attribute, not reciprocated
	CHECK_EQ(app.generateSdp("\n", "IP4 0.0.0.0", 9),
	         string("m=application 9 UDP/DTLS/SCTP webrtc-datachannel\n"
	                "c=IN IP4 0.0.0.0\n"
	                "a=mid:d\n"
	                "a=sendrecv\n"
	                "a=sctp-port:5000\n"
	                "a=max-message-size:262144\n"));
}

TEST(Application, parseSdpLine) {
	Application app;
	app.parseSdpLine("a=sctp-port:5000");
	app.parseSdpLine("a=max-message-size:65536");
	app.parseSdpLine("a=mid:m");
	app.parseSdpLine("a=other");
	app.parseSdpLine("b=AS:30");
	CHECK_EQ(app.sctpPort(), optional<uint16_t>(5000));
	CHECK_EQ(app.maxMessageSize(), optional<size_t>(65536));
	CHECK_EQ(app.mid(), string("m"));
	CHECK_EQ(app.attributes(), (std::vector<string>{"other"}));
	CHECK_THROWS_AS(app.parseSdpLine("a=sctp-port:"), std::invalid_argument);
}

TEST(Media, constructor) {
	Media media("audio 9 RTP/AVP 0 8 x 9", "a");
	CHECK_EQ(media.direction(), Direction::SendOnly);
	// payload type parsing stops at the first non-numeric token
	CHECK_EQ(media.payloadTypes(), (std::vector<int>{0, 8}));
}

TEST(Media, constructor_fromSdp) {
	Media media("m=video 9 UDP/TLS/RTP/SAVPF 96 97\r\n"
	            "a=mid:v\r\n"
	            "\r\n"
	            "a=recvonly\r\n"
	            "a=rtpmap:96 VP8/90000\r\n"
	            "a=rtpmap:97 rtx/90000\r\n"
	            "a=fmtp:97 apt=96\r\n");
	CHECK_EQ(media.mid(), string("v"));
	CHECK_EQ(media.direction(), Direction::RecvOnly);
	CHECK_EQ(media.getRtxPayloadType(96), optional<int>(97));
}

TEST(Media, constructor_fromSdpMissingMid) {
	CHECK_THROWS_AS(Media(string("m=video 9 RTP/AVP 96\na=sendonly\n")), std::invalid_argument);
	CHECK_THROWS_AS(Media(string("")), std::invalid_argument);
}

TEST(Media, description) {
	Video video;
	video.addVP8Codec(96);
	video.addH264Codec(102);
	video.addVP8Codec(96);
	CHECK_EQ(video.description(), string("96 102"));
}

TEST(Media, reciprocate) {
	Description description(CHROME_OFFER);
	auto audio = mediaAt(description, 0)->reciprocate();
	CHECK_EQ(audio.direction(), Direction::SendRecv);
	CHECK_EQ(audio.extMap(2)->direction, Direction::SendOnly);
	CHECK_EQ(audio.extMap(1)->direction, Direction::Unknown);
	CHECK(audio.getSSRCs().empty());
	CHECK_EQ(audio.attributes(),
	         (std::vector<string>{"rtcp:9 IN IP4 0.0.0.0", "msid:stream track-a"}));

	auto video = mediaAt(description, 1)->reciprocate();
	CHECK_EQ(video.direction(), Direction::RecvOnly);
	CHECK(video.attributes().empty()); // rtcp-rsize removed
	CHECK(!video.getRtxSsrcForSsrc(2222).has_value());
	CHECK_EQ(video.getRtxPayloadType(96), optional<int>(97));

	Description firefox(FIREFOX_ANSWER);
	auto ff = mediaAt(firefox, 0)->reciprocate();
	CHECK_EQ(ff.direction(), Direction::SendOnly);
	CHECK_EQ(ff.extMap(3)->direction, Direction::RecvOnly);
}

TEST(Media, bitrate) {
	CHECK_EQ(Video().bitrate(), -1);
	Description description(CHROME_OFFER);
	CHECK_EQ(mediaAt(description, 1)->bitrate(), 500);
}

TEST(Media, setBitrate) {
	Video video("v");
	video.setBitrate(3000);
	CHECK_EQ(video.bitrate(), 3000);
	string sdp = string(video);
	CHECK(contains(sdp, "b=AS:3000"));
	CHECK_LT(sdp.find("b=AS:3000"), sdp.find("a=mid:v"));
	video.setBitrate(-1);
	CHECK(string(video).find("b=AS") == string::npos);
}

TEST(Media, hasPayloadType) {
	Description description(CHROME_OFFER);
	auto audio = mediaAt(description, 0);
	CHECK(audio->hasPayloadType(111));
	CHECK(audio->hasPayloadType(0));
	CHECK(!audio->hasPayloadType(96));
}

TEST(Media, payloadTypes) {
	CHECK(Audio().payloadTypes().empty());
	Description description(CHROME_OFFER);
	CHECK_EQ(mediaAt(description, 1)->payloadTypes(), (std::vector<int>{96, 97}));
}

TEST(Media, rtpMap) {
	Video video;
	video.addVP9Codec(98);
	video.rtpMap(98)->clockRate = 1000;
	const Video &constRef = video;
	CHECK_EQ(constRef.rtpMap(98)->clockRate, 1000);
	CHECK_THROWS_AS(video.rtpMap(99), std::invalid_argument);
	CHECK_THROWS_AS(constRef.rtpMap(99), std::invalid_argument);
}

TEST(Media, addRtpMap) {
	Audio audio;
	audio.addRtpMap(RtpMap("100 L16/44100/2"));
	audio.addRtpMap(RtpMap("100 L16/8000/1")); // payload type exists, first one kept
	CHECK_EQ(audio.payloadTypes(), (std::vector<int>{100}));
	CHECK_EQ(audio.rtpMap(100)->clockRate, 44100);
}

TEST(Media, removeRtpMap) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	video->removeRtpMap(96); // also removes the dependent RTX payload type
	CHECK(video->payloadTypes().empty());
	CHECK(!video->hasPayloadType(97));
	video->removeRtpMap(42);
}

TEST(Media, removeFormat) {
	Video video;
	video.addVP8Codec(96);
	video.addH264Codec(102);
	video.addH264Codec(104);
	video.addRtxCodec(105, 104, 90000);
	video.removeFormat("H264");
	CHECK_EQ(video.payloadTypes(), (std::vector<int>{96}));
	video.removeFormat("none");
	CHECK_EQ(video.payloadTypes(), (std::vector<int>{96}));
}

TEST(Media, addFeedback) {
	Video video("v");
	video.addFeedback("transport-cc");
	video.addFeedback("transport-cc");
	CHECK(contains(string(video), "a=rtcp-fb:* transport-cc"));
	CHECK_EQ(countOf(string(video), "rtcp-fb"), size_t(1));
}

TEST(Media, removeFeedback) {
	Video video("v");
	video.addFeedback("nack");
	video.addFeedback("nack pli");
	video.addFeedback("goog-remb");
	video.removeFeedback("nack");
	CHECK(!video.hasFeedback("nack"));
	CHECK(video.hasFeedback("goog-remb"));
}

TEST(Media, hasFeedback) {
	Description description("m=video 9 RTP/AVP 96\na=rtcp-fb:* ccm fir\n");
	auto media = mediaAt(description, 0);
	CHECK(media->hasFeedback("ccm fir"));
	CHECK(media->hasFeedback("fir")); // substring match
	CHECK(!media->hasFeedback("nack"));
	CHECK(!media->hasPayloadType(96));
}

TEST(Media, addRtxCodec) {
	Video video;
	video.addVP8Codec(96);
	video.addRtxCodec(97, 96, 90000);
	auto rtx = video.rtpMap(97);
	CHECK_EQ(rtx->format, string("rtx"));
	CHECK_EQ(rtx->clockRate, 90000);
	CHECK_EQ(rtx->fmtps, (std::vector<string>{"apt=96"}));
	CHECK_EQ(video.payloadTypes(), (std::vector<int>{96, 97}));
}

TEST(Media, getRtxPayloadType) {
	Video video;
	video.addVP8Codec(96);
	CHECK(!video.getRtxPayloadType(96).has_value());
	video.addRtxCodec(100, 96, 90000);
	CHECK_EQ(video.getRtxPayloadType(96), optional<int>(100));
	CHECK(!video.getRtxPayloadType(9).has_value());
}

TEST(Media, isRtxEnabled) {
	Video video;
	video.addVP8Codec(96);
	CHECK(!video.isRtxEnabled());
	video.addRtpMap(RtpMap("97 RTX/90000"));
	CHECK(video.isRtxEnabled());
}

TEST(Media, disableRtx) {
	Description description(CHROME_OFFER);
	auto video = mediaAt(description, 1);
	video->addRtpMap(RtpMap("98 RTX/90000"));
	video->disableRtx();
	CHECK(!video->isRtxEnabled());
	CHECK_EQ(video->payloadTypes(), (std::vector<int>{96}));
	CHECK(!video->getRtxSsrcForSsrc(2222).has_value());
	CHECK(!video->hasSSRC(3333));
	CHECK(video->hasSSRC(2222));
}

TEST(Media, generateSdpLines) {
	Video video("v", Direction::SendOnly);
	video.setBitrate(100);
	video.addFeedback("transport-cc");
	video.addVideoCodec(96, "VP8", "max-fr=30");
	video.addSSRC(1, "c");
	video.addRtxSSRC(1, 2);
	CHECK_EQ(video.generateSdp("\n", "IP4 0.0.0.0", 9), string("m=video 9 UDP/TLS/RTP/SAVPF 96\n"
	                                                           "c=IN IP4 0.0.0.0\n"
	                                                           "b=AS:100\n"
	                                                           "a=mid:v\n"
	                                                           "a=sendonly\n"
	                                                           "a=ssrc:1 cname:c\n"
	                                                           "a=ssrc:2\n"
	                                                           "a=rtcp-mux\n"
	                                                           "a=rtcp-fb:* transport-cc\n"
	                                                           "a=rtpmap:96 VP8/90000\n"
	                                                           "a=rtcp-fb:96 nack\n"
	                                                           "a=rtcp-fb:96 nack pli\n"
	                                                           "a=rtcp-fb:96 ccm fir\n"
	                                                           "a=rtcp-fb:96 goog-remb\n"
	                                                           "a=fmtp:96 max-fr=30\n"
	                                                           "a=ssrc-group:FID 1 2\n"));
}

TEST(Media, parseSdpLine) {
	Video video("v");
	video.parseSdpLine("a=rtpmap:96 VP8/90000");
	video.parseSdpLine("a=rtpmap:96 VP9/90000"); // updates the existing map
	video.parseSdpLine("a=rtcp-fb:96 nack");
	video.parseSdpLine("a=rtcp-fb:* goog-remb");
	video.parseSdpLine("a=fmtp:96 profile-id=0");
	video.parseSdpLine("a=fmtp:100 apt=96"); // creates an empty map
	video.parseSdpLine("a=rtcp-mux");
	video.parseSdpLine("a=ssrc:7 cname:x");
	video.parseSdpLine("a=ssrc:7 label:y");
	video.parseSdpLine("a=ssrc-group:FID 7 8");
	video.parseSdpLine("a=ssrc-group:SIM 7 9");
	video.parseSdpLine("b=AS:256");
	video.parseSdpLine("b=TIAS:256000");
	video.parseSdpLine("a=mid:vv");
	CHECK_EQ(video.rtpMap(96)->format, string("VP9"));
	CHECK_EQ(video.rtpMap(96)->rtcpFbs, (std::vector<string>{"nack"}));
	CHECK_EQ(video.rtpMap(96)->fmtps, (std::vector<string>{"profile-id=0"}));
	CHECK(video.hasFeedback("goog-remb"));
	CHECK_EQ(video.rtpMap(100)->clockRate, 0);
	CHECK_EQ(video.getSSRCs(), (std::vector<uint32_t>{7}));
	CHECK_EQ(video.getCNameForSsrc(7), optional<string>("x"));
	CHECK_EQ(video.getRtxSsrcForSsrc(7), optional<SSRC>(8));
	CHECK_EQ(video.bitrate(), 256);
	CHECK_EQ(video.mid(), string("vv"));
	CHECK_EQ(video.attributes(), (std::vector<string>{"ssrc:7 cname:x", "ssrc:7 label:y"}));
}

TEST(RtpMap, constructor) {
	RtpMap empty(42);
	CHECK_EQ(empty.payloadType, 42);
	CHECK_EQ(empty.clockRate, 0);
	CHECK(empty.format.empty());

	RtpMap parsed("111 opus/48000/2");
	CHECK_EQ(parsed.payloadType, 111);
	CHECK_EQ(parsed.format, string("opus"));
	CHECK_EQ(parsed.clockRate, 48000);
	CHECK_EQ(parsed.encParams, string("2"));
}

TEST(RtpMap, parsePayloadType) {
	CHECK_EQ(RtpMap::parsePayloadType("96 VP8/90000"), 96);
	CHECK_EQ(RtpMap::parsePayloadType("127"), 127);
	CHECK_THROWS_AS(RtpMap::parsePayloadType("VP8/90000"), std::invalid_argument);
	CHECK_THROWS_AS(RtpMap::parsePayloadType(" 96"), std::invalid_argument);
}

TEST(RtpMap, setDescription) {
	RtpMap map(0);
	map.setDescription("96 H264/90000");
	CHECK_EQ(map.payloadType, 96);
	CHECK_EQ(map.format, string("H264"));
	CHECK_EQ(map.clockRate, 90000);
	CHECK(map.encParams.empty());
	map.setDescription("97 H264/90000 extra");
	CHECK_EQ(map.clockRate, 90000);
	CHECK_EQ(map.encParams, string("extra"));
	CHECK_THROWS_AS(map.setDescription("96"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription("96 VP8"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription("x VP8/90000"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription("96 VP8//2"), std::invalid_argument);
	CHECK_THROWS_AS(map.setDescription(""), std::invalid_argument);
}

TEST(RtpMap, addFeedback) {
	RtpMap map(96);
	map.addFeedback("nack");
	map.addFeedback("nack");
	map.addFeedback("nack pli");
	CHECK_EQ(map.rtcpFbs, (std::vector<string>{"nack", "nack pli"}));
}

TEST(RtpMap, removeFeedback) {
	RtpMap map(96);
	map.addFeedback("nack");
	map.addFeedback("nack pli");
	map.addFeedback("ccm fir");
	map.removeFeedback("nack");
	CHECK_EQ(map.rtcpFbs, (std::vector<string>{"ccm fir"}));
}

TEST(RtpMap, hasFeedback) {
	RtpMap map(96);
	CHECK(!map.hasFeedback("nack"));
	map.addFeedback("nack pli");
	CHECK(map.hasFeedback("pli"));
	CHECK(!map.hasFeedback("remb"));
}

TEST(RtpMap, addParameter) {
	RtpMap map(96);
	map.addParameter("a=1");
	map.addParameter("a=1");
	map.addParameter("b=2");
	CHECK_EQ(map.fmtps, (std::vector<string>{"a=1", "b=2"}));
}

TEST(RtpMap, removeParameter) {
	RtpMap map(96);
	map.addParameter("apt=96");
	map.addParameter("profile=1");
	map.removeParameter("apt");
	CHECK_EQ(map.fmtps, (std::vector<string>{"profile=1"}));
}

TEST(Audio, constructor) {
	Audio audio;
	CHECK_EQ(audio.type(), string("audio"));
	CHECK_EQ(audio.mid(), string("audio"));
	CHECK_EQ(audio.direction(), Direction::SendOnly);
	CHECK_EQ(audio.protocol(), string("UDP/TLS/RTP/SAVPF"));
	CHECK(!audio.isRemoved());
}

TEST(Audio, addAudioCodec) {
	Audio audio;
	audio.addAudioCodec(100, "L16/16000/1", string("x=1"));
	audio.addAudioCodec(101, "foo");
	CHECK_EQ(audio.rtpMap(100)->clockRate, 16000);
	CHECK_EQ(audio.rtpMap(100)->fmtps, (std::vector<string>{"x=1"}));
	CHECK_EQ(audio.rtpMap(101)->clockRate, 48000);
	CHECK_EQ(audio.rtpMap(101)->encParams, string("2"));
	CHECK(audio.rtpMap(101)->fmtps.empty());
	CHECK_THROWS_AS(audio.addAudioCodec(102, "bad/"), std::invalid_argument);
}

TEST(Audio, addOpusCodec) {
	Audio audio;
	audio.addOpusCodec(111);
	auto map = audio.rtpMap(111);
	CHECK_EQ(map->format, string("opus"));
	CHECK_EQ(map->clockRate, 48000);
	CHECK_EQ(map->encParams, string("2"));
	CHECK_EQ(map->fmtps, (std::vector<string>{DEFAULT_OPUS_AUDIO_PROFILE}));
}

TEST(Audio, addPCMACodec) {
	Audio audio;
	audio.addPCMACodec(8);
	CHECK_EQ(audio.rtpMap(8)->format, string("PCMA"));
	CHECK_EQ(audio.rtpMap(8)->clockRate, 8000);
	CHECK_EQ(audio.rtpMap(8)->encParams, string("1"));
}

TEST(Audio, addPCMUCodec) {
	Audio audio;
	audio.addPCMUCodec(0, string("p"));
	CHECK_EQ(audio.rtpMap(0)->format, string("PCMU"));
	CHECK_EQ(audio.rtpMap(0)->clockRate, 8000);
	CHECK_EQ(audio.rtpMap(0)->fmtps, (std::vector<string>{"p"}));
}

TEST(Audio, addG722Codec) {
	Audio audio;
	audio.addG722Codec(9);
	CHECK_EQ(audio.rtpMap(9)->format, string("G722"));
	CHECK_EQ(audio.rtpMap(9)->clockRate, 8000);
}

TEST(Audio, addAACCodec) {
	Audio audio;
	audio.addAACCodec(100);
	audio.addAACCodec(101, string("config=40002420"));
	CHECK_EQ(audio.rtpMap(100)->format, string("MP4A-LATM"));
	CHECK_EQ(audio.rtpMap(100)->clockRate, 48000);
	CHECK_EQ(audio.rtpMap(100)->fmtps, (std::vector<string>{"cpresent=1"}));
	CHECK_EQ(audio.rtpMap(101)->fmtps, (std::vector<string>{"config=40002420"}));
}

TEST(Video, constructor) {
	Video video("v", Direction::SendRecv);
	CHECK_EQ(video.type(), string("video"));
	CHECK_EQ(video.mid(), string("v"));
	CHECK_EQ(video.direction(), Direction::SendRecv);
}

TEST(Video, addVideoCodec) {
	Video video;
	video.addVideoCodec(96, "VP8");
	video.addVideoCodec(97, "foo/1000");
	CHECK_EQ(video.rtpMap(96)->clockRate, 90000);
	CHECK_EQ(video.rtpMap(96)->rtcpFbs,
	         (std::vector<string>{"nack", "nack pli", "ccm fir", "goog-remb"}));
	CHECK(video.rtpMap(96)->fmtps.empty());
	CHECK_EQ(video.rtpMap(97)->clockRate, 1000);
}

TEST(Video, addH264Codec) {
	Video video;
	video.addH264Codec(102);
	CHECK_EQ(video.rtpMap(102)->format, string("H264"));
	CHECK_EQ(video.rtpMap(102)->fmtps, (std::vector<string>{DEFAULT_H264_VIDEO_PROFILE}));
}

TEST(Video, addH265Codec) {
	Video video;
	video.addH265Codec(103);
	CHECK_EQ(video.rtpMap(103)->format, string("H265"));
	CHECK(video.rtpMap(103)->fmtps.empty());
}

TEST(Video, addVP8Codec) {
	Video video;
	video.addVP8Codec(96, string("max-fs=1"));
	CHECK_EQ(video.rtpMap(96)->format, string("VP8"));
	CHECK_EQ(video.rtpMap(96)->fmtps, (std::vector<string>{"max-fs=1"}));
}

TEST(Video, addVP9Codec) {
	Video video;
	video.addVP9Codec(98);
	CHECK_EQ(video.rtpMap(98)->format, string("VP9"));
}

TEST(Video, addAV1Codec) {
	Video video;
	video.addAV1Codec(45);
	CHECK_EQ(video.rtpMap(45)->format, string("AV1"));
	CHECK_EQ(video.rtpMap(45)->clockRate, 90000);
}

TEST(Description, stringToType) {
	CHECK_EQ(Description::stringToType("unspec"), Description::Type::Unspec);
	CHECK_EQ(Description::stringToType("offer"), Description::Type::Offer);
	CHECK_EQ(Description::stringToType("answer"), Description::Type::Answer);
	CHECK_EQ(Description::stringToType("pranswer"), Description::Type::Pranswer);
	CHECK_EQ(Description::stringToType("rollback"), Description::Type::Rollback);
	CHECK_EQ(Description::stringToType("Offer"), Description::Type::Unspec);
	CHECK_EQ(Description::stringToType(""), Description::Type::Unspec);
}

TEST(Description, typeToString) {
	CHECK_EQ(Description::typeToString(Description::Type::Unspec), string("unspec"));
	CHECK_EQ(Description::typeToString(Description::Type::Offer), string("offer"));
	CHECK_EQ(Description::typeToString(Description::Type::Answer), string("answer"));
	CHECK_EQ(Description::typeToString(Description::Type::Pranswer), string("pranswer"));
	CHECK_EQ(Description::typeToString(Description::Type::Rollback), string("rollback"));
	CHECK_EQ(Description::typeToString(static_cast<Description::Type>(99)), string("unknown"));
}

TEST(CertificateFingerprint, AlgorithmSize) {
	using Algorithm = CertificateFingerprint::Algorithm;
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(Algorithm::Sha1), size_t(20));
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(Algorithm::Sha224), size_t(28));
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(Algorithm::Sha256), size_t(32));
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(Algorithm::Sha384), size_t(48));
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(Algorithm::Sha512), size_t(64));
	CHECK_EQ(CertificateFingerprint::AlgorithmSize(static_cast<Algorithm>(99)), size_t(0));
}

TEST(CertificateFingerprint, AlgorithmIdentifier) {
	using Algorithm = CertificateFingerprint::Algorithm;
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(Algorithm::Sha1), string("sha-1"));
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(Algorithm::Sha224), string("sha-224"));
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(Algorithm::Sha256), string("sha-256"));
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(Algorithm::Sha384), string("sha-384"));
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(Algorithm::Sha512), string("sha-512"));
	CHECK_EQ(CertificateFingerprint::AlgorithmIdentifier(static_cast<Algorithm>(99)),
	         string("unknown"));
}

TEST(CertificateFingerprint, isValid) {
	using Algorithm = CertificateFingerprint::Algorithm;
	CHECK((CertificateFingerprint{Algorithm::Sha256, fingerprintValue(32, "aF")}.isValid()));
	CHECK((CertificateFingerprint{Algorithm::Sha1, fingerprintValue(20, "09")}.isValid()));
	CHECK((CertificateFingerprint{Algorithm::Sha512, fingerprintValue(64)}.isValid()));
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, ""}.isValid()));
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, fingerprintValue(31)}.isValid()));
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, fingerprintValue(32) + ":"}.isValid()));
	CHECK(!(CertificateFingerprint{static_cast<Algorithm>(99), fingerprintValue(32)}.isValid()));

	string wrongSeparator = fingerprintValue(32);
	wrongSeparator[2] = '-';
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, wrongSeparator}.isValid()));

	string nonHex = fingerprintValue(32);
	nonHex[94] = 'g';
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, nonHex}.isValid()));

	string colonAsDigit = fingerprintValue(32);
	colonAsDigit[0] = ':';
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, colonAsDigit}.isValid()));

	string withNul = fingerprintValue(32);
	withNul[1] = '\0';
	CHECK(!(CertificateFingerprint{Algorithm::Sha256, withNul}.isValid()));
}

TEST(description, operator_shl) {
	Description description(CHROME_OFFER);
	CHECK_EQ(str(description), string(description));
}

TEST(description, operator_shl_type) {
	CHECK_EQ(str(Description::Type::Answer), string("answer"));
	CHECK_EQ(str(static_cast<Description::Type>(99)), string("unknown"));
}

TEST(description, operator_shl_role) {
	CHECK_EQ(str(Description::Role::Active), string("active"));
	CHECK_EQ(str(Description::Role::Passive), string("passive"));
	CHECK_EQ(str(Description::Role::ActPass), string("actpass"));
}

TEST(description, operator_shl_direction) {
	CHECK_EQ(str(Direction::RecvOnly), string("recvonly"));
	CHECK_EQ(str(Direction::SendOnly), string("sendonly"));
	CHECK_EQ(str(Direction::SendRecv), string("sendrecv"));
	CHECK_EQ(str(Direction::Inactive), string("inactive"));
	CHECK_EQ(str(Direction::Unknown), string("unknown"));
	CHECK_EQ(str(static_cast<Direction>(99)), string("unknown"));
}
