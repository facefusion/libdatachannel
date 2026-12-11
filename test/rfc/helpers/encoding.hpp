/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Byte helpers, SHA-1 and base64, implemented here so the stories check the library against
// independent code, whatever its TLS backend

#pragma once

#include "harness.hpp"

namespace story {

inline uint16_t be16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be24(const uint8_t *p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }
inline uint32_t be32(const uint8_t *p) {
	return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

inline vector<uint8_t> toBytes(const string &s) { return vector<uint8_t>(s.begin(), s.end()); }

// SHA-1 (RFC 3174) and base64, to compute Sec-WebSocket-Accept independently of the library
inline vector<uint8_t> sha1(const string &message) {
	uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
	vector<uint8_t> m(message.begin(), message.end());
	uint64_t bits = uint64_t(m.size()) * 8;
	m.push_back(0x80);
	while (m.size() % 64 != 56)
		m.push_back(0);
	for (int i = 7; i >= 0; --i)
		m.push_back(uint8_t(bits >> (8 * i)));
	auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
	for (size_t chunk = 0; chunk < m.size(); chunk += 64) {
		uint32_t w[80];
		for (int i = 0; i < 16; ++i)
			w[i] = be32(&m[chunk + 4 * i]);
		for (int i = 16; i < 80; ++i)
			w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
		for (int i = 0; i < 80; ++i) {
			uint32_t f, k;
			if (i < 20) {
				f = (b & c) | (~b & d);
				k = 0x5A827999;
			} else if (i < 40) {
				f = b ^ c ^ d;
				k = 0x6ED9EBA1;
			} else if (i < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8F1BBCDC;
			} else {
				f = b ^ c ^ d;
				k = 0xCA62C1D6;
			}
			uint32_t t = rol(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol(b, 30);
			b = a;
			a = t;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
	}
	vector<uint8_t> out;
	for (uint32_t v : h)
		for (int i = 3; i >= 0; --i)
			out.push_back(uint8_t(v >> (8 * i)));
	return out;
}

inline string base64(const vector<uint8_t> &data) {
	static const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	string out;
	size_t i = 0;
	for (; i + 2 < data.size(); i += 3) {
		uint32_t v = uint32_t(data[i]) << 16 | uint32_t(data[i + 1]) << 8 | data[i + 2];
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += table[(v >> 6) & 63];
		out += table[v & 63];
	}
	if (i + 1 == data.size()) {
		uint32_t v = uint32_t(data[i]) << 16;
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += "==";
	} else if (i + 2 == data.size()) {
		uint32_t v = uint32_t(data[i]) << 16 | uint32_t(data[i + 1]) << 8;
		out += table[v >> 18];
		out += table[(v >> 12) & 63];
		out += table[(v >> 6) & 63];
		out += '=';
	}
	return out;
}

} // namespace story
