/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// Wire classification (RFC 7983 demultiplexing, RFC 5761 RTP/RTCP), and parsers for the
// cleartext parts of DTLS handshakes and STUN messages

#pragma once

#include "encoding.hpp"
#include "story.hpp"

namespace story {

enum class Kind { Stun, Dtls, Rtp, Rtcp, Other };

inline Kind classify(const vector<uint8_t> &d) {
	if (d.empty())
		return Kind::Other;
	uint8_t b = d[0];
	if (b <= 3)
		return Kind::Stun;
	if (b >= 20 && b <= 63)
		return Kind::Dtls;
	if (b >= 128 && b <= 191) {
		if (d.size() >= 2 && d[1] >= 192 && d[1] <= 223)
			return Kind::Rtcp;
		return Kind::Rtp;
	}
	return Kind::Other;
}

struct DtlsHandshake {
	uint8_t recordContentType;
	uint16_t recordVersion;
	uint8_t msgType;
	vector<uint8_t> body; // only when the message is not fragmented
};

// Extracts the unencrypted DTLS handshake messages (epoch 0) from a datagram
inline vector<DtlsHandshake> parseDtlsHandshakes(const vector<uint8_t> &d) {
	vector<DtlsHandshake> out;
	size_t pos = 0;
	while (pos + 13 <= d.size()) {
		uint8_t type = d[pos];
		uint16_t version = be16(&d[pos + 1]);
		uint16_t epoch = be16(&d[pos + 3]);
		uint16_t length = be16(&d[pos + 11]);
		size_t body = pos + 13;
		if (body + length > d.size())
			break;
		if (type == 22 && epoch == 0 && length >= 12) {
			const uint8_t *h = &d[body];
			uint32_t msgLength = be24(h + 1);
			uint32_t fragOffset = be24(h + 6);
			uint32_t fragLength = be24(h + 9);
			DtlsHandshake hs{type, version, h[0], {}};
			if (fragOffset == 0 && fragLength == msgLength && 12 + fragLength <= length)
				hs.body.assign(h + 12, h + 12 + fragLength);
			out.push_back(std::move(hs));
		}
		pos = body + length;
	}
	return out;
}

struct Hello {
	uint16_t version = 0;
	vector<uint16_t> cipherSuites;          // ClientHello: offered, ServerHello: selected
	vector<std::pair<uint16_t, vector<uint8_t>>> extensions;

	const vector<uint8_t> *extension(uint16_t type) const {
		for (const auto &[t, data] : extensions)
			if (t == type)
				return &data;
		return nullptr;
	}
};

// Parses a DTLS ClientHello (msgType 1) or ServerHello (msgType 2) body
inline std::optional<Hello> parseHello(uint8_t msgType, const vector<uint8_t> &b) {
	try {
		Hello h;
		size_t p = 0;
		auto need = [&](size_t n) {
			if (p + n > b.size())
				throw std::out_of_range("hello");
		};
		need(2 + 32 + 1);
		h.version = be16(&b[p]);
		p += 2 + 32;
		size_t sidLen = b[p++];
		need(sidLen);
		p += sidLen;
		if (msgType == 1) {
			need(1);
			size_t cookieLen = b[p++];
			need(cookieLen + 2);
			p += cookieLen;
			size_t csLen = be16(&b[p]);
			p += 2;
			need(csLen);
			for (size_t i = 0; i + 1 < csLen; i += 2)
				h.cipherSuites.push_back(be16(&b[p + i]));
			p += csLen;
			need(1);
			size_t compLen = b[p++];
			need(compLen);
			p += compLen;
		} else {
			need(3);
			h.cipherSuites.push_back(be16(&b[p]));
			p += 3; // cipher suite + compression method
		}
		if (p + 2 <= b.size()) {
			size_t extLen = be16(&b[p]);
			p += 2;
			size_t end = std::min(b.size(), p + extLen);
			while (p + 4 <= end) {
				uint16_t type = be16(&b[p]);
				size_t len = be16(&b[p + 2]);
				p += 4;
				if (p + len > end)
					break;
				h.extensions.emplace_back(type, vector<uint8_t>(b.begin() + p, b.begin() + p + len));
				p += len;
			}
		}
		return h;
	} catch (const std::out_of_range &) {
		return std::nullopt;
	}
}

// STUN message (RFC 8489 section 5)
struct StunMessage {
	uint16_t type = 0;
	uint16_t length = 0;
	uint32_t cookie = 0;
	vector<uint8_t> transactionId;
	vector<std::pair<uint16_t, vector<uint8_t>>> attributes; // in order
	vector<size_t> attributeOffsets;                         // offset of each attribute header
	bool wellFormed = false;

	uint16_t method() const { return (type & 0x000F) | ((type & 0x00E0) >> 1) | ((type & 0x3E00) >> 2); }
	uint16_t cls() const { return ((type & 0x0010) >> 4) | ((type & 0x0100) >> 7); } // 0 req, 1 ind, 2 ok, 3 err

	const vector<uint8_t> *attribute(uint16_t t) const {
		for (const auto &[at, value] : attributes)
			if (at == t)
				return &value;
		return nullptr;
	}
};

inline StunMessage parseStun(const vector<uint8_t> &d) {
	StunMessage m;
	if (d.size() < 20)
		return m;
	m.type = be16(&d[0]);
	m.length = be16(&d[2]);
	m.cookie = be32(&d[4]);
	m.transactionId.assign(d.begin() + 8, d.begin() + 20);
	size_t pos = 20;
	while (pos + 4 <= d.size()) {
		uint16_t t = be16(&d[pos]);
		size_t len = be16(&d[pos + 2]);
		if (pos + 4 + len > d.size())
			return m;
		m.attributeOffsets.push_back(pos);
		m.attributes.emplace_back(t, vector<uint8_t>(d.begin() + pos + 4, d.begin() + pos + 4 + len));
		pos += 4 + ((len + 3) & ~size_t(3));
	}
	m.wellFormed = (pos == d.size());
	return m;
}

inline uint32_t crc32(const uint8_t *data, size_t size) {
	uint32_t crc = 0xFFFFFFFF;
	for (size_t i = 0; i < size; ++i) {
		crc ^= data[i];
		for (int k = 0; k < 8; ++k)
			crc = (crc >> 1) ^ (0xEDB88320 & (0 - (crc & 1)));
	}
	return ~crc;
}

} // namespace story
