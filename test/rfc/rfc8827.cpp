/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8827: WebRTC Security Architecture (DTLS with ECDSA or RSA keys)

#include "helpers/encoding.hpp"
#include "helpers/fixtures.hpp"
#include "helpers/peers.hpp"
#include "helpers/sdp.hpp"
#include "helpers/wire.hpp"
#include "helpers/wiretap.hpp"

using namespace rtc;
using namespace std;
using namespace story;

namespace {

bool openChannel(Peers &peers) {
	shared_ptr<DataChannel> remote;
	mutex m;
	peers.pc2->onDataChannel([&](shared_ptr<DataChannel> dc) {
		lock_guard lock(m);
		remote = dc;
	});
	auto local = peers.pc1->createDataChannel("security");
	bool open = waitFor([&] {
		lock_guard lock(m);
		return remote && remote->isOpen() && local->isOpen();
	});
	peers.pc2->onDataChannel(nullptr);
	return open;
}

string upper(string s) {
	transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(toupper(c)); });
	return s;
}

#if STORY_HAVE_SOCKETS
bool isForwardSecret(uint16_t suite) {
	static const vector<uint16_t> ecdhe = {0xC009, 0xC00A, 0xC013, 0xC014, 0xC023, 0xC024, 0xC027,
	                                       0xC028, 0xC02B, 0xC02C, 0xC02F, 0xC030, 0xCCA8, 0xCCA9,
	                                       0x009E, 0x009F, 0xCCAA, 0x1301, 0x1302, 0x1303};
	return find(ecdhe.begin(), ecdhe.end(), suite) != ecdhe.end();
}

bool isAead(uint16_t suite) {
	static const vector<uint16_t> aead = {0xC02B, 0xC02C, 0xC02F, 0xC030, 0xCCA8, 0xCCA9,
	                                      0x009E, 0x009F, 0xCCAA, 0x1301, 0x1302, 0x1303};
	return find(aead.begin(), aead.end(), suite) != aead.end();
}
#endif

} // namespace

TestResult test_rfc8827_dtls_parameters() {
	return run("RFC 8827", "The DTLS handshake uses DTLS 1.2, ECDHE and the mandatory cipher suite", [](Story &s) {
		requireSockets();
#if STORY_HAVE_SOCKETS
		WireTap tap;
		Peers peers;
		tap.attach(peers);
		peers.create();
		s.given("two peers with default (ECDSA) certificates connected through a tap");
		s.expect(openChannel(peers), "6.5", "a data channel opens");

		s.then("the ClientHello offers DTLS 1.2 and the mandatory algorithms");
		auto client = tap.hello(1);
		s.expect(client.has_value(), "6.5", "a ClientHello is seen on the wire");
		s.expect(client->version == 0xFEFD, "6.5", "the client offers DTLS 1.2");
		auto &suites = client->cipherSuites;
		s.expect(find(suites.begin(), suites.end(), 0xC02B) != suites.end(), "6.5",
		         "TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256 is offered");
		auto groups = client->list(10);
		s.expect(find(groups.begin(), groups.end(), 0x0017) != groups.end(), "6.5", "the P-256 curve is offered");
		auto profiles = client->list(14);
		s.expect(find(profiles.begin(), profiles.end(), 0x0001) != profiles.end(), "6.5", "the SRTP_AES128_CM_HMAC_SHA1_80 protection profile is offered");

		s.and_("the ServerHello selects a forward secret, AEAD cipher suite with DTLS 1.2");
		auto server = tap.hello(2);
		s.expect(server.has_value(), "6.5", "a ServerHello is seen on the wire");
		s.expect(server->version == 0xFEFD, "6.5", "DTLS 1.2 is negotiated");
		s.expect(isForwardSecret(server->cipherSuites[0]), "6.5",
		         "a cipher suite with perfect forward secrecy is favored");
		s.expect(isAead(server->cipherSuites[0]), "6.5", "an AEAD cipher suite is favored");
#endif
	});
}

TestResult test_rfc8827_fingerprint_in_sdp() {
	return run("RFC 8827", "Each peer advertises a SHA-256 fingerprint of its certificate", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two peers with default certificates");
		s.expect(openChannel(peers), "6.5", "a data channel opens");
		s.then("both descriptions carry a sha-256 fingerprint and they differ");
		auto offer = peers.descriptions(1).front();
		auto answer = peers.descriptions(2).front();
		auto f1 = findAttribute(sessionSection(offer), "fingerprint");
		if (!f1)
			f1 = findAttribute(mediaSection(offer, 0), "fingerprint");
		auto f2 = findAttribute(sessionSection(answer), "fingerprint");
		if (!f2)
			f2 = findAttribute(mediaSection(answer, 0), "fingerprint");
		s.expect(f1 && startsWith(*f1, "sha-256 "), "6.5", "the offer has a sha-256 fingerprint");
		s.expect(f2 && startsWith(*f2, "sha-256 "), "6.5", "the answer has a sha-256 fingerprint");
		s.expect(*f1 != *f2, "6.5", "each peer has its own certificate");
	});
}

TestResult test_rfc8827_rsa_and_ecdsa() {
	return run("RFC 8827", "Peers with RSA and ECDSA certificates interoperate", [](Story &s) {
		Peers peers;
		peers.config1.certificateType = CertificateType::Rsa;
		peers.config2.certificateType = CertificateType::Ecdsa;
		peers.create();
		s.given("peer 1 with an RSA certificate and peer 2 with an ECDSA certificate");
		s.when("they connect");
		s.then("the DTLS handshake succeeds and a data channel opens");
		s.expect(openChannel(peers), "6.5", "RSA and ECDSA keys can be mixed");
	});
}

TestResult test_rfc8827_wrong_fingerprint() {
	return run("RFC 8827", "A peer whose certificate does not match the signaled fingerprint is rejected", [](Story &s) {
		Peers peers;
		peers.mangleAnswer = [](Description &d) {
			auto f = d.fingerprint();
			if (f) {
				auto &c = f->value[0];
				c = (c == 'F' || c == 'f') ? '0' : char(c == '9' ? 'A' : c + 1);
				d.setFingerprint(*f);
			}
		};
		peers.create();
		s.given("an answer whose fingerprint was altered in signaling");
		s.when("the peers try to connect");
		auto local = peers.pc1->createDataChannel("mitm");
		bool connected = peers.waitConnected(5s);
		s.then("the DTLS handshake is rejected and no data flows");
		s.expect(!connected, "6.5", "the certificate must match the fingerprint from signaling");
		s.expect(!local->isOpen(), "6.5", "no data channel opens");
	});
}

TestResult test_rfc8827_certificate_from_pem() {
	return run("RFC 8827", "A peer configured with a PEM certificate advertises its fingerprint", [](Story &s) {
		Peers peers;
		peers.config1.certificatePemFile = fixtures::localhost().certFile;
		peers.config1.keyPemFile = fixtures::localhost().keyFile;
		peers.config2.certificatePemFile = fixtures::rsa().certFile;
		peers.config2.keyPemFile = fixtures::rsa().keyFile;
		peers.create();
		s.given("peer 1 with an ECDSA PEM certificate and peer 2 with an RSA PEM certificate");
		s.expect(openChannel(peers), "6.5", "the peers connect");
		s.then("each description carries the SHA-256 fingerprint of the configured certificate");
		auto offer = peers.descriptions(1).front();
		auto answer = peers.descriptions(2).front();
		s.expect(upper(offer).find(fixtures::localhost().fingerprint) != string::npos, "6.5",
		         "the offer fingerprint is the ECDSA certificate's fingerprint");
		s.expect(upper(answer).find(fixtures::rsa().fingerprint) != string::npos, "6.5",
		         "the answer fingerprint is the RSA certificate's fingerprint");
	});
}
