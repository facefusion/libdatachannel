/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Session churn through the C API, the way facefusion drives it: two peer
 * connections (one configured like facefusion's server), VP8 tracks with
 * packetizers and RTCP handlers, a few frames each way, then deletion.
 * Prints the heap bytes in use (mallinfo2, glibc) as cycles accumulate.
 *
 *   g++ -std=c++17 -O1 -Iinclude test/integration/capi_churn.cpp \
 *       -L<build> -ldatachannel -Wl,-rpath,<build> -lpthread -o capi_churn
 *   ./capi_churn [cycles] [delete]   # "delete" also calls rtcDeleteTrack
 */

#include "rtc/rtc.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <string>
#include <thread>
#include <vector>

struct Peer {
	int pc = 0;
	std::atomic<bool> gathered{false};
};

static void RTC_API onGathering(int, rtcGatheringState s, void *p) {
	if (s == RTC_GATHERING_COMPLETE)
		static_cast<Peer *>(p)->gathered = true;
}

static int track(int pc, rtcDirection dir, const char *mid, uint32_t ssrc) {
	rtcTrackInit init = {};
	init.direction = dir;
	init.codec = RTC_CODEC_VP8;
	init.payloadType = 96;
	init.ssrc = ssrc;
	init.mid = mid;
	init.name = "video";
	return rtcAddTrackEx(pc, &init);
}

static std::string localDescription(int pc) {
	std::vector<char> b(65536);
	return rtcGetLocalDescription(pc, b.data(), int(b.size())) > 0 ? std::string(b.data()) : "";
}

static bool cycle(bool deleteTracks) {
	Peer a, b;
	rtcConfiguration ca = {}, cb = {};
	cb.enableIceUdpMux = true;
	cb.forceMediaTransport = true;
	cb.disableAutoNegotiation = true; // facefusion side
	a.pc = rtcCreatePeerConnection(&ca);
	b.pc = rtcCreatePeerConnection(&cb);
	rtcSetUserPointer(a.pc, &a);
	rtcSetGatheringStateChangeCallback(a.pc, onGathering);
	int as = track(a.pc, RTC_DIRECTION_SENDONLY, "0", 1001),
	    ar = track(a.pc, RTC_DIRECTION_RECVONLY, "1", 1002);
	rtcPacketizerInit pi = {};
	pi.ssrc = 1001;
	pi.cname = "x";
	pi.payloadType = 96;
	pi.clockRate = 90000;
	pi.maxFragmentSize = 1200;
	rtcSetVP8Packetizer(as, &pi);
	rtcChainRtcpSrReporter(as);
	rtcSetVP8Depacketizer(ar);
	rtcChainRtcpReceivingSession(ar);
	int br = track(b.pc, RTC_DIRECTION_RECVONLY, "0", 44),
	    bs = track(b.pc, RTC_DIRECTION_SENDONLY, "1", 42);
	rtcSetVP8Depacketizer(br);
	rtcChainRtcpReceivingSession(br);
	rtcPacketizerInit po = pi;
	po.ssrc = 42;
	rtcSetVP8Packetizer(bs, &po);
	rtcChainRtcpSrReporter(bs);
	rtcChainRtcpNackResponder(bs, 512);
	rtcSetLocalDescription(a.pc, "offer");
	for (int i = 0; i < 500 && !a.gathered; ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	rtcSetRemoteDescription(b.pc, localDescription(a.pc).c_str(), "offer");
	rtcSetLocalDescription(b.pc, "answer");
	rtcSetRemoteDescription(a.pc, localDescription(b.pc).c_str(), "answer");
	bool open = false;
	for (int i = 0; i < 1000 && !(open = rtcIsOpen(as) && rtcIsOpen(bs)); ++i)
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	std::vector<char> frame(3000, 'x');
	for (int i = 0; open && i < 10; ++i) {
		rtcSetTrackRtpTimestamp(as, i * 3000);
		rtcSendMessage(as, frame.data(), int(frame.size()));
		rtcSetTrackRtpTimestamp(bs, i * 3000);
		rtcSendMessage(bs, frame.data(), int(frame.size()));
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	rtcDeletePeerConnection(b.pc);
	rtcDeletePeerConnection(a.pc);
	if (deleteTracks)
		for (int t : {as, ar, br, bs})
			rtcDeleteTrack(t);
	return open;
}

int main(int argc, char **argv) {
	int cycles = argc > 1 ? atoi(argv[1]) : 200;
	bool deleteTracks = argc > 2 && std::strcmp(argv[2], "delete") == 0;
	rtcInitLogger(RTC_LOG_NONE, nullptr);
	for (int i = 0; i < 5; ++i)
		cycle(deleteTracks);
	malloc_trim(0);
	size_t base = mallinfo2().uordblks;
	int opened = 0;
	for (int i = 1; i <= cycles; ++i) {
		opened += cycle(deleteTracks);
		if (i % (cycles / 4) == 0) {
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			size_t now = mallinfo2().uordblks;
			std::printf("cycle %4d: heap in use %+8.1f KiB (%.2f KiB/cycle), opened %d/%d\n", i,
			            (double(now) - double(base)) / 1024,
			            (double(now) - double(base)) / 1024 / i, opened, i);
			std::fflush(stdout);
		}
	}
	rtcCleanup();
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	std::printf("after rtcCleanup: heap in use %+8.1f KiB\n",
	            (double(mallinfo2().uordblks) - double(base)) / 1024);
}
