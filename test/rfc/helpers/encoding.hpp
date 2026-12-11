/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Byte helpers, SHA-1, SHA-256 and base64, implemented here so the stories check the library
// against independent code, whatever its TLS backend

#pragma once

#include "story.hpp"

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

// SHA-256 (FIPS 180-4), to compute certificate fingerprints independently of the TLS backend
inline vector<uint8_t> sha256(const vector<uint8_t> &message) {
	static const uint32_t k[64] = {
	    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
	    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
	    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
	    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
	    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
	    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
	    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
	    0xc67178f2};
	uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	                 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	vector<uint8_t> m = message;
	uint64_t bits = uint64_t(m.size()) * 8;
	m.push_back(0x80);
	while (m.size() % 64 != 56)
		m.push_back(0);
	for (int i = 7; i >= 0; --i)
		m.push_back(uint8_t(bits >> (8 * i)));
	auto ror = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
	for (size_t chunk = 0; chunk < m.size(); chunk += 64) {
		uint32_t w[64];
		for (int i = 0; i < 16; ++i)
			w[i] = be32(&m[chunk + 4 * i]);
		for (int i = 16; i < 64; ++i) {
			uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
		for (int i = 0; i < 64; ++i) {
			uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
			uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
			hh = g;
			g = f;
			f = e;
			e = d + t1;
			d = c;
			c = b;
			b = a;
			a = t1 + t2;
		}
		h[0] += a;
		h[1] += b;
		h[2] += c;
		h[3] += d;
		h[4] += e;
		h[5] += f;
		h[6] += g;
		h[7] += hh;
	}
	vector<uint8_t> out;
	for (uint32_t v : h)
		for (int i = 3; i >= 0; --i)
			out.push_back(uint8_t(v >> (8 * i)));
	return out;
}

// Decodes base64, ignoring whitespace and padding
inline vector<uint8_t> unbase64(const string &text) {
	static const string table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	vector<uint8_t> out;
	uint32_t buffer = 0;
	int bits = 0;
	for (char ch : text) {
		auto pos = table.find(ch);
		if (pos == string::npos)
			continue;
		buffer = (buffer << 6) | uint32_t(pos);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out.push_back(uint8_t(buffer >> bits));
		}
	}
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
