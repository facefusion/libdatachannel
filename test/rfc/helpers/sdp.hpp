/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// SDP text helpers, to check what was actually signaled

#pragma once

#include "harness.hpp"

namespace story {

inline vector<string> sdpLines(const string &sdp) {
	vector<string> lines;
	std::istringstream in(sdp);
	string line;
	while (std::getline(in, line)) {
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (!line.empty())
			lines.push_back(line);
	}
	return lines;
}

inline string joinSdp(const vector<string> &lines) {
	string out;
	for (const auto &l : lines)
		out += l + "\r\n";
	return out;
}

inline bool startsWith(const string &s, const string &prefix) {
	return s.compare(0, prefix.size(), prefix) == 0;
}

// Returns the lines of the m= section with the given index (0-based), m= line included
inline vector<string> mediaSection(const string &sdp, size_t index) {
	vector<string> section;
	size_t current = 0;
	bool inside = false;
	for (const auto &line : sdpLines(sdp)) {
		if (startsWith(line, "m=")) {
			if (inside)
				break;
			if (current++ == index)
				inside = true;
		}
		if (inside)
			section.push_back(line);
	}
	return section;
}

inline size_t mediaCount(const string &sdp) {
	size_t count = 0;
	for (const auto &line : sdpLines(sdp))
		if (startsWith(line, "m="))
			++count;
	return count;
}

inline vector<string> sessionSection(const string &sdp) {
	vector<string> section;
	for (const auto &line : sdpLines(sdp)) {
		if (startsWith(line, "m="))
			break;
		section.push_back(line);
	}
	return section;
}

inline std::optional<string> findAttribute(const vector<string> &lines, const string &name) {
	for (const auto &line : lines) {
		if (line == "a=" + name)
			return string();
		if (startsWith(line, "a=" + name + ":"))
			return line.substr(name.size() + 3);
	}
	return std::nullopt;
}

inline vector<string> findAttributes(const vector<string> &lines, const string &name) {
	vector<string> values;
	for (const auto &line : lines) {
		if (line == "a=" + name)
			values.push_back("");
		else if (startsWith(line, "a=" + name + ":"))
			values.push_back(line.substr(name.size() + 3));
	}
	return values;
}

} // namespace story
