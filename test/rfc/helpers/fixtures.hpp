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

#include "harness.hpp"

#ifndef RTC_STORY_FIXTURES_DIR
#define RTC_STORY_FIXTURES_DIR "test/rfc/fixtures"
#endif

namespace story::fixtures {

struct Certificate {
	string certFile;
	string keyFile;
	string fingerprint; // SHA-256, as printed by openssl x509 -noout -fingerprint -sha256
};

inline Certificate localhost() {
	return {RTC_STORY_FIXTURES_DIR "/localhost.cert.pem", RTC_STORY_FIXTURES_DIR "/localhost.key.pem",
	        "8F:95:3B:2E:B3:8A:E2:F2:6A:E3:3A:88:4C:FC:C7:38:64:7B:07:4D:3B:70:3C:DF:ED:BA:7D:DA:27:FD:88:D0"};
}

inline Certificate rsa() {
	return {RTC_STORY_FIXTURES_DIR "/rsa.cert.pem", RTC_STORY_FIXTURES_DIR "/rsa.key.pem",
	        "3F:B7:1E:F2:C5:B6:01:DB:31:98:F0:14:F5:F2:57:AB:CF:3B:93:0D:B4:E1:96:BC:80:3C:42:A5:58:63:8A:CD"};
}

} // namespace story::fixtures
