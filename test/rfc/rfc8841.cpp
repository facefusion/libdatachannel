/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8841: Session Description Protocol (SDP) Offer/Answer Procedures for
// Stream Control Transmission Protocol (SCTP) over DTLS Transport

#include "helpers/peers.hpp"
#include "helpers/sdp.hpp"

#include <regex>

using namespace rtc;
using namespace std;
using namespace story;

namespace {

shared_ptr<DataChannel> connectChannel(Peers &peers) {
	auto dc = peers.pc1->createDataChannel("sdp");
	waitFor([&] { return dc->isOpen(); });
	return dc;
}

// Rewrites the max-message-size attribute of an SDP, or removes it when value is empty
function<string(string)> rewriteMaxMessageSize(optional<string> value, bool answersOnly = true) {
	return [value, answersOnly](string sdp) {
		if (answersOnly && sdp.find("a=setup:actpass") != string::npos)
			return sdp; // leave offers alone
		vector<string> out;
		for (const auto &l : sdpLines(sdp)) {
			if (startsWith(l, "a=max-message-size:")) {
				if (value)
					out.push_back("a=max-message-size:" + *value);
				continue;
			}
			out.push_back(l);
		}
		return joinSdp(out);
	};
}

} // namespace

TestResult test_rfc8841_application_section() {
	return run("RFC 8841", "Data channels are described by an SCTP over DTLS m= section", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("a peer offering a data channel");
		auto dc = connectChannel(peers);
		s.expect(dc->isOpen(), "4", "the data channel opens");
		auto offer = peers.descriptions(1).front();
		auto answer = peers.descriptions(2).front();
		s.then("the offer and answer use UDP/DTLS/SCTP with the webrtc-datachannel format");
		for (const auto &sdp : {offer, answer}) {
			auto section = mediaSection(sdp, 0);
			s.expect(!section.empty() && regex_match(section[0], regex("m=application [0-9]+ UDP/DTLS/SCTP webrtc-datachannel")),
			         "4.1", "the m= line is \"application <port> UDP/DTLS/SCTP webrtc-datachannel\"");
			auto port = findAttribute(section, "sctp-port");
			s.expect(port && regex_match(*port, regex("[0-9]+")) && stoi(*port) > 0 && stoi(*port) < 65536,
			         "5", "a=sctp-port carries the SCTP port");
			auto size = findAttribute(section, "max-message-size");
			s.expect(size && regex_match(*size, regex("[0-9]+")), "6",
			         "a=max-message-size carries the largest message the peer can receive");
			auto setup = findAttribute(section, "setup");
			s.expect(setup.has_value(), "9.1 (RFC 8842)", "the DTLS role is signaled with a=setup");
			auto fingerprint = findAttribute(section, "fingerprint");
			if (!fingerprint)
				fingerprint = findAttribute(sessionSection(sdp), "fingerprint");
			s.expect(fingerprint.has_value(), "9.1 (RFC 8842)", "the certificate fingerprint is signaled");
		}
		s.expect(findAttribute(mediaSection(offer, 0), "setup") == string("actpass"), "9.1 (RFC 8842)",
		         "the offerer uses a=setup:actpass");
		auto answerSetup = findAttribute(mediaSection(answer, 0), "setup").value_or("");
		s.expect(answerSetup == "active" || answerSetup == "passive", "9.1 (RFC 8842)",
		         "the answerer picks active or passive");
	});
}

TestResult test_rfc8841_remote_max_message_size() {
	return run("RFC 8841", "A peer never sends a message larger than the remote maximum", [](Story &s) {
		Peers peers;
		peers.rewriteSdp = rewriteMaxMessageSize(string("1024"));
		peers.create();
		s.given("an answer that announces a=max-message-size:1024");
		auto dc = connectChannel(peers);
		s.expect(dc->isOpen(), "6.1", "the data channel opens");
		s.then("the sender's maximum message size is 1024");
		s.expect(dc->maxMessageSize() == 1024, "6.1",
		         "the sender adopts the size announced by the receiver");
		s.when("the application tries to send 2048 bytes");
		bool refused = false;
		try {
			refused = !dc->send(binary(2048, byte(1)));
		} catch (const exception &) {
			refused = true;
		}
		s.expect(refused, "6.1", "a message larger than the remote maximum is not sent");
	});
}

TestResult test_rfc8841_default_max_message_size() {
	return run("RFC 8841", "Without a=max-message-size the maximum is 64 KiB", [](Story &s) {
		Peers peers;
		peers.rewriteSdp = rewriteMaxMessageSize(nullopt);
		peers.create();
		s.given("an answer without a=max-message-size");
		auto dc = connectChannel(peers);
		s.expect(dc->isOpen(), "6.1", "the data channel opens");
		s.then("the sender assumes the default of 65536 bytes");
		s.expect(peers.pc1->remoteMaxMessageSize() == 65536, "6.1",
		         "the default maximum message size is 64K");
	});
}

TestResult test_rfc8841_unlimited_max_message_size() {
	return run("RFC 8841", "a=max-message-size:0 means messages of any size", [](Story &s) {
		const size_t localLimit = 128 * 1024 * 1024;
		Peers peers;
		peers.config1.maxMessageSize = localLimit;
		peers.rewriteSdp = rewriteMaxMessageSize(string("0"));
		peers.create();
		s.given("an answer announcing a=max-message-size:0, to a sender with a 128 MiB local limit");
		auto dc = connectChannel(peers);
		s.expect(dc->isOpen(), "6.1", "the data channel opens");
		s.then("only the sender's own limit applies, the remote side imposes none");
		s.expect(peers.pc1->remoteMaxMessageSize() == localLimit, "6.1",
		         "0 indicates that the peer can handle messages of any size");
	});
}
