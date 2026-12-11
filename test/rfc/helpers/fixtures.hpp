/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Test fixtures for the RFC story tests, stored in test/rfc/fixtures/
//
// The certificates and keys are test-only and self-signed, trusted by nothing but these tests:
// - localhost: ECDSA P-256, CN=localhost, subjectAltName=DNS:localhost (no IP address)
// - rsa: RSA 2048, CN=rfc-story-rsa

#pragma once

#include "encoding.hpp"

#ifndef RTC_STORY_FIXTURES_DIR
#define RTC_STORY_FIXTURES_DIR "test/rfc/fixtures"
#endif

namespace story::fixtures {

inline string path(const string &name) { return string(RTC_STORY_FIXTURES_DIR) + "/" + name; }

inline string read(const string &file) {
	std::ifstream in(file, std::ios::binary);
	if (!in)
		throw std::runtime_error("Missing test fixture " + file);
	return string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// SHA-256 fingerprint of a PEM certificate, as uppercase hex separated by colons (RFC 8122)
inline string fingerprint(const string &pem) {
	const string begin = "-----BEGIN CERTIFICATE-----", end = "-----END CERTIFICATE-----";
	auto from = pem.find(begin), to = pem.find(end);
	if (from == string::npos || to == string::npos)
		throw std::runtime_error("Invalid PEM certificate");
	auto der = unbase64(pem.substr(from + begin.size(), to - from - begin.size()));
	static const char *hex = "0123456789ABCDEF";
	string out;
	for (uint8_t b : sha256(der)) {
		if (!out.empty())
			out += ':';
		out += hex[b >> 4];
		out += hex[b & 0xF];
	}
	return out;
}

struct Certificate {
	string certFile;
	string keyFile;
	string fingerprint() const { return fixtures::fingerprint(read(certFile)); }
};

inline Certificate localhost() { return {path("localhost.cert.pem"), path("localhost.key.pem")}; }

inline Certificate rsa() { return {path("rsa.cert.pem"), path("rsa.key.pem")}; }

} // namespace story::fixtures
