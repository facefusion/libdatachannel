/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/rtc.hpp"

#include "impl/track.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

#if RTC_ENABLE_MEDIA

using namespace rtc;
using namespace std::chrono_literals;

using Direction = Description::Direction;

namespace {

template <typename Predicate>
bool waitFor(Predicate predicate, std::chrono::milliseconds timeout = 5000ms) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!predicate()) {
		if (std::chrono::steady_clock::now() > end)
			return false;
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

const SSRC Ssrc = 1234;

Description::Video videoDescription(string mid = "video",
                                    Direction direction = Direction::SendRecv) {
	Description::Video video(std::move(mid), direction);
	video.addH264Codec(96);
	video.addSSRC(Ssrc, "video-send");
	return video;
}

shared_ptr<Track> makeStandalone(Description::Media description = videoDescription()) {
	return std::make_shared<Track>(
	    std::make_shared<impl::Track>(weak_ptr<impl::PeerConnection>(), std::move(description)));
}

binary rtpPacket(uint16_t sequence, size_t payloadSize = 4) {
	binary data(12 + payloadSize, byte(0xAA));
	data[0] = byte(0x80);
	data[1] = byte(96);
	data[2] = byte(sequence >> 8);
	data[3] = byte(sequence & 0xFF);
	for (int i = 4; i < 8; ++i)
		data[i] = byte(0);
	data[8] = byte((Ssrc >> 24) & 0xFF);
	data[9] = byte((Ssrc >> 16) & 0xFF);
	data[10] = byte((Ssrc >> 8) & 0xFF);
	data[11] = byte(Ssrc & 0xFF);
	return data;
}

struct CountingHandler final : MediaHandler {
	std::atomic<int> media_ = 0;
	void media(const Description::Media &) override { ++media_; }
};

// Two PeerConnections on loopback, pc1 sending a video track to pc2
struct Loopback {
	shared_ptr<PeerConnection> pc1;
	shared_ptr<PeerConnection> pc2;
	shared_ptr<Track> local;
	std::mutex mutex;
	shared_ptr<Track> remote;
	std::function<void(shared_ptr<Track>)> setup; // called on the remote track before open

	explicit Loopback(std::function<void(shared_ptr<Track>)> remoteSetup = nullptr,
	                  Configuration config = {}) {
		setup = std::move(remoteSetup);
		config.bindAddress = "127.0.0.1";
		pc1 = std::make_shared<PeerConnection>(config);
		pc2 = std::make_shared<PeerConnection>(config);
		link(pc1, pc2);
		link(pc2, pc1);
		pc2->onTrack([this](shared_ptr<Track> track) {
			if (setup)
				setup(track);
			std::lock_guard lock(mutex);
			remote = std::move(track);
		});
		local = pc1->addTrack(videoDescription());
		pc1->setLocalDescription();
	}

	~Loopback() {
		pc1->close();
		pc2->close();
	}

	static void link(shared_ptr<PeerConnection> from, shared_ptr<PeerConnection> to) {
		weak_ptr<PeerConnection> weakTo = to;
		from->onLocalDescription([weakTo](Description description) {
			if (auto pc = weakTo.lock())
				pc->setRemoteDescription(std::move(description));
		});
		from->onLocalCandidate([weakTo](Candidate candidate) {
			if (auto pc = weakTo.lock())
				pc->addRemoteCandidate(std::move(candidate));
		});
	}

	shared_ptr<Track> remoteTrack() {
		std::lock_guard lock(mutex);
		return remote;
	}

	bool waitOpen() {
		return waitFor([&]() {
			auto r = remoteTrack();
			return local->isOpen() && r && r->isOpen();
		});
	}
};

} // namespace

TEST(Track, constructor) {
	auto track = makeStandalone();
	CHECK_EQ(track->mid(), string("video"));
	CHECK(!track->isOpen());
	CHECK(!track->isClosed());
}

TEST(Track, destructor) {
	auto impl = std::make_shared<impl::Track>(weak_ptr<impl::PeerConnection>(), videoDescription());
	{
		Track track(impl);
		track.onMessage([](message_variant) {});
	}
	CHECK(!impl->messageCallback);
	CHECK(!impl->isClosed());
}

TEST(Track, mid) { CHECK_EQ(makeStandalone(videoDescription("m7"))->mid(), string("m7")); }

TEST(Track, direction) {
	CHECK(makeStandalone(videoDescription("v", Direction::RecvOnly))->direction() ==
	      Direction::RecvOnly);
}

TEST(Track, description) {
	auto description = makeStandalone()->description();
	CHECK(description.hasSSRC(Ssrc));
	CHECK(description.hasPayloadType(96));
}

TEST(Track, setDescription) {
	auto track = makeStandalone();
	auto updated = videoDescription("video", Direction::SendOnly);
	updated.addSSRC(5678, "other");
	track->setDescription(updated);
	CHECK(track->direction() == Direction::SendOnly);
	CHECK(track->description().hasSSRC(5678));
	CHECK_THROWS_AS(track->setDescription(videoDescription("wrong")), std::logic_error);
}

TEST(Track, close) {
	auto track = makeStandalone();
	int closed = 0;
	track->onClosed([&]() { ++closed; });
	track->close();
	CHECK(track->isClosed());
	CHECK_EQ(closed, 1);
	CHECK_THROWS_AS(track->send(rtpPacket(0)), std::runtime_error);
}

TEST(Track, send) {
	std::mutex mutex;
	std::vector<binary> received;
	Loopback loopback([&](shared_ptr<Track> track) {
		track->onMessage(
		    [&](binary data) {
			    std::lock_guard lock(mutex);
			    received.push_back(std::move(data));
		    },
		    nullptr);
	});
	CHECK(loopback.waitOpen());
	for (uint16_t i = 0; i < 3; ++i)
		loopback.local->send(rtpPacket(i));
	auto raw = rtpPacket(3);
	loopback.local->send(raw.data(), raw.size());
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return received.size() == 4;
	}));
	std::lock_guard lock(mutex);
	for (uint16_t i = 0; i < 4; ++i)
		CHECK_EQ(received[i], rtpPacket(i));
}

TEST(Track, send_notOpen) {
	auto track = makeStandalone();
	CHECK_THROWS_AS(track->send(rtpPacket(0)), std::runtime_error);
	auto recvOnly = makeStandalone(videoDescription("v", Direction::RecvOnly));
	CHECK(!recvOnly->send(rtpPacket(0))); // wrong direction
}

TEST(Track, isOpen) {
	Loopback loopback;
	CHECK(!loopback.local->isOpen());
	CHECK(loopback.waitOpen());
	loopback.local->close();
	CHECK(!loopback.local->isOpen());
}

TEST(Track, isClosed) {
	auto track = makeStandalone();
	CHECK(!track->isClosed());
	track->close();
	CHECK(track->isClosed());
}

TEST(Track, maxMessageSize) {
	CHECK_EQ(makeStandalone()->maxMessageSize(), size_t(RTC_DEFAULT_MTU - 60));
	Configuration config;
	config.mtu = 1500;
	Loopback loopback(nullptr, config);
	CHECK_EQ(loopback.local->maxMessageSize(), size_t(1500 - 60));
}

TEST(Track, sendFrame) {
	std::mutex mutex;
	std::vector<std::pair<binary, uint32_t>> frames;
	Loopback loopback([&](shared_ptr<Track> track) {
		track->setMediaHandler(std::make_shared<H264RtpDepacketizer>());
		track->onFrame([&](binary data, FrameInfo info) {
			std::lock_guard lock(mutex);
			frames.emplace_back(std::move(data), info.timestamp);
		});
	});
	auto config = std::make_shared<RtpPacketizationConfig>(Ssrc, "video-send", 96,
	                                                       H264RtpPacketizer::ClockRate);
	loopback.local->setMediaHandler(
	    std::make_shared<H264RtpPacketizer>(NalUnit::Separator::StartSequence, config));
	CHECK(loopback.waitOpen());

	// A single IDR NAL unit with a start sequence, then a large one which is fragmented
	binary small = {byte(0), byte(0), byte(0), byte(1), byte(0x65), byte(1), byte(2), byte(3)};
	binary large = {byte(0), byte(0), byte(0), byte(1), byte(0x65)};
	large.resize(5 + 3000, byte(0x42));
	loopback.local->sendFrame(small, FrameInfo(uint32_t(9000)));
	loopback.local->sendFrame(large.data(), large.size(), FrameInfo(uint32_t(18000)));
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return frames.size() == 2;
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(frames[0].first, small);
	CHECK_EQ(frames[0].second, uint32_t(9000));
	CHECK_EQ(frames[1].first, large);
	CHECK_EQ(frames[1].second, uint32_t(18000));
}

TEST(Track, sendFrame_notOpen) {
	auto track = makeStandalone();
	CHECK_THROWS_AS(track->sendFrame(binary{byte(0)}, FrameInfo(uint32_t(0))), std::runtime_error);
}

TEST(Track, onFrame) {
	auto impl = std::make_shared<impl::Track>(weak_ptr<impl::PeerConnection>(), videoDescription());
	Track track(impl);
	impl->incoming(make_message(binary{byte(5)}, std::make_shared<FrameInfo>(uint32_t(77))));
	impl->open(nullptr);
	std::vector<uint32_t> timestamps;
	// Setting the callback flushes pending frames
	track.onFrame([&](binary, FrameInfo info) { timestamps.push_back(info.timestamp); });
	CHECK_EQ(timestamps, std::vector<uint32_t>{77});
}

TEST(Track, setMediaHandler) {
	auto track = makeStandalone();
	auto handler = std::make_shared<CountingHandler>();
	track->setMediaHandler(handler);
	CHECK(track->getMediaHandler() == handler);
	CHECK_EQ(handler->media_.load(), 1);
	track->setMediaHandler(nullptr);
	CHECK(!track->getMediaHandler());
}

TEST(Track, chainMediaHandler) {
	auto track = makeStandalone();
	auto first = std::make_shared<CountingHandler>();
	auto second = std::make_shared<CountingHandler>();
	track->chainMediaHandler(first); // no handler yet: becomes the handler
	CHECK(track->getMediaHandler() == first);
	track->chainMediaHandler(second);
	CHECK(track->getMediaHandler() == first);
	CHECK(first->next() == second);
	CHECK_EQ(second->media_.load(), 1);
}

TEST(Track, requestKeyframe) {
	std::atomic<int> plis = 0;
	std::atomic<int> packets = 0;
	Loopback loopback([&](shared_ptr<Track> track) {
		track->setMediaHandler(std::make_shared<RtcpReceivingSession>());
		track->onMessage([&](message_variant) { ++packets; });
	});
	loopback.local->setMediaHandler(std::make_shared<PliHandler>([&]() { ++plis; }));
	CHECK(loopback.waitOpen());
	// The receiving session learns the media SSRC from incoming RTP
	CHECK(waitFor([&]() {
		loopback.local->send(rtpPacket(1));
		return packets > 0;
	}));
	auto remote = loopback.remoteTrack();
	CHECK(remote->requestKeyframe());
	CHECK(remote->requestKeyframe(Ssrc, true));
	// The second request is a FIR retransmission with the same sequence number: deduplicated
	CHECK(waitFor([&]() { return plis >= 1; }));
}

TEST(Track, requestKeyframe_unsupported) {
	CHECK(!makeStandalone()->requestKeyframe()); // no handler
	Description::Audio audio("audio", Direction::SendRecv);
	audio.addOpusCodec(111);
	auto audioTrack = makeStandalone(audio);
	audioTrack->setMediaHandler(std::make_shared<RtcpReceivingSession>());
	CHECK(!audioTrack->requestKeyframe()); // only for video
}

TEST(Track, requestBitrate) {
	std::atomic<unsigned int> bitrate = 0;
	Loopback loopback([&](shared_ptr<Track> track) {
		track->setMediaHandler(std::make_shared<RtcpReceivingSession>());
	});
	loopback.local->setMediaHandler(
	    std::make_shared<RembHandler>([&](unsigned int value) { bitrate = value; }));
	CHECK(loopback.waitOpen());
	CHECK(loopback.remoteTrack()->requestBitrate(300000));
	// REMB encodes the bitrate with an 18-bit mantissa, 300000 is exact
	CHECK(waitFor([&]() { return bitrate == 300000; }));
	CHECK(!makeStandalone()->requestBitrate(1000)); // no handler
}

TEST(Track, sendRtcpApp) {
	std::mutex mutex;
	optional<std::tuple<string, uint8_t, binary>> app;
	Loopback loopback([&](shared_ptr<Track> track) {
		track->setMediaHandler(std::make_shared<RtcpAppHandler>(
		    [&](const RtcpAppName name, uint8_t subtype, binary data) {
			    std::lock_guard lock(mutex);
			    app.emplace(string(name.data(), name.size()), subtype, std::move(data));
		    }));
	});
	CHECK(loopback.waitOpen());
	const binary payload = {byte(1), byte(2), byte(3), byte(4)};
	loopback.local->sendRtcpApp(Ssrc, RtcpAppName{'T', 'E', 'S', 'T'}, 5, payload);
	CHECK(waitFor([&]() {
		std::lock_guard lock(mutex);
		return app.has_value();
	}));
	std::lock_guard lock(mutex);
	CHECK_EQ(std::get<0>(*app), string("TEST"));
	CHECK_EQ(std::get<1>(*app), uint8_t(5));
	CHECK_EQ(std::get<2>(*app), payload);
}

TEST(Track, sendRtcpApp_notOpen) {
	auto track = makeStandalone();
	CHECK_THROWS_AS(track->sendRtcpApp(Ssrc, RtcpAppName{'A', 'B', 'C', 'D'}, 0),
	                std::runtime_error);
}

TEST(Track, getMediaHandler) {
	auto track = makeStandalone();
	CHECK(!track->getMediaHandler());
	auto handler = std::make_shared<CountingHandler>();
	track->setMediaHandler(handler);
	CHECK(track->getMediaHandler() == handler);
	CHECK(track->getRtcpHandler() == handler); // deprecated alias
}

#endif
