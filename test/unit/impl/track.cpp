/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/internals.hpp"
#include "impl/track.hpp"

#include <stdexcept>

#if RTC_ENABLE_MEDIA

using namespace rtc;

using Direction = Description::Direction;

namespace {

using ImplTrack = impl::Track;

shared_ptr<ImplTrack> makeTrack(Direction direction = Direction::SendRecv, string mid = "video") {
	Description::Video video(std::move(mid), direction);
	video.addH264Codec(96);
	return std::make_shared<ImplTrack>(weak_ptr<impl::PeerConnection>(), std::move(video));
}

// A minimal RTP packet (version 2, payload type 96)
message_ptr rtp(uint8_t marker = 0) {
	binary data(12 + 4, byte(0));
	data[0] = byte(0x80);
	data[1] = byte(96 | marker);
	return make_message(std::move(data));
}

// A minimal RTCP receiver report (payload type 201)
message_ptr rtcp() {
	binary data(8, byte(0));
	data[0] = byte(0x80);
	data[1] = byte(201);
	data[3] = byte(1);
	return make_message(std::move(data));
}

struct RecordingHandler final : MediaHandler {
	int mediaCalls = 0;
	string lastMid;
	int incomingCalls = 0;
	int outgoingCalls = 0;
	bool dropIncoming = false;
	bool dropOutgoing = false;
	bool duplicateIncoming = false;
	bool throwIncoming = false;
	bool sendOnIncoming = false;

	void media(const Description::Media &desc) override {
		++mediaCalls;
		lastMid = desc.mid();
	}

	void incoming(message_vector &messages, const message_callback &send) override {
		++incomingCalls;
		if (throwIncoming)
			throw std::runtime_error("incoming");
		if (sendOnIncoming)
			send(rtcp());
		if (dropIncoming)
			messages.clear();
		if (duplicateIncoming && !messages.empty())
			messages.push_back(messages.front());
	}

	bool sendOnOutgoing = false;

	void outgoing(message_vector &messages, const message_callback &send) override {
		++outgoingCalls;
		if (sendOnOutgoing)
			send(rtcp());
		if (dropOutgoing)
			messages.clear();
	}
};

} // namespace

TEST(Track, constructor) {
	auto track = makeTrack(Direction::RecvOnly, "m1");
	CHECK_EQ(track->mid(), string("m1"));
	CHECK(track->direction() == Direction::RecvOnly);
	CHECK(!track->isOpen());
	CHECK(!track->isClosed());
	CHECK(!track->messageCallback);
	CHECK(!track->getMediaHandler());
}

TEST(Track, constructor_sendOnlyDiscardsMessages) {
	auto track = makeTrack(Direction::SendOnly);
	CHECK(track->messageCallback); // a discarding callback is installed
}

TEST(Track, destructor) {
	int closed = 0;
	auto handler = std::make_shared<RecordingHandler>();
	{
		auto track = makeTrack();
		track->closedCallback = [&]() { ++closed; };
		track->setMediaHandler(handler);
	}
	CHECK_EQ(closed, 1);
	CHECK_EQ(handler.use_count(), 1); // released by close()
}

TEST(Track, mid) { CHECK_EQ(makeTrack(Direction::SendRecv, "abc")->mid(), string("abc")); }

TEST(Track, direction) {
	CHECK(makeTrack(Direction::SendOnly)->direction() == Direction::SendOnly);
	CHECK(makeTrack(Direction::Inactive)->direction() == Direction::Inactive);
}

TEST(Track, description) {
	auto description = makeTrack()->description();
	CHECK_EQ(description.type(), string("video"));
	CHECK(description.hasPayloadType(96));
}

TEST(Track, setDescription) {
	auto track = makeTrack(Direction::SendRecv, "video");
	auto handler = std::make_shared<RecordingHandler>();
	track->setMediaHandler(handler);
	CHECK_EQ(handler->mediaCalls, 1);

	Description::Video updated("video", Direction::RecvOnly);
	updated.addH264Codec(102);
	track->setDescription(updated);
	CHECK(track->direction() == Direction::RecvOnly);
	CHECK(track->description().hasPayloadType(102));
	CHECK_EQ(handler->mediaCalls, 2); // handler notified
}

TEST(Track, setDescription_midMismatch) {
	auto track = makeTrack(Direction::SendRecv, "video");
	CHECK_THROWS_AS(track->setDescription(Description::Video("other")), std::logic_error);
	CHECK_EQ(track->mid(), string("video"));
}

TEST(Track, close) {
	auto track = makeTrack();
	int closed = 0;
	track->closedCallback = [&]() { ++closed; };
	track->setMediaHandler(std::make_shared<RecordingHandler>());
	track->close();
	CHECK(track->isClosed());
	CHECK(!track->isOpen());
	CHECK_EQ(closed, 1);
	CHECK(!track->getMediaHandler());
	CHECK(!track->closedCallback);
	track->close();
	CHECK_EQ(closed, 1);
	CHECK_THROWS_AS(track->outgoing(rtp()), std::runtime_error);
}

TEST(Track, receive) {
	auto track = makeTrack();
	CHECK(!track->receive());
	track->incoming(rtp());
	auto next = track->receive();
	CHECK(next);
	CHECK_EQ(std::get<binary>(*next).size(), size_t(16));
	CHECK(!track->receive());
}

TEST(Track, receive_controlIsCopied) {
	auto track = makeTrack();
	auto message = rtcp();
	message->type = Message::Control;
	track->incoming(message);
	auto next = track->receive();
	CHECK(next);
	CHECK_EQ(std::get<binary>(*next).size(), size_t(8));
	CHECK_EQ(message->size(), size_t(8)); // the shared message is left intact
}

TEST(Track, peek) {
	auto track = makeTrack();
	CHECK(!track->peek());
	track->incoming(rtp());
	CHECK(track->peek());
	CHECK(track->peek());
	CHECK_EQ(track->availableAmount(), size_t(16));
}

TEST(Track, availableAmount) {
	auto track = makeTrack();
	CHECK_EQ(track->availableAmount(), size_t(0));
	track->incoming(rtp());
	track->incoming(rtcp());
	CHECK_EQ(track->availableAmount(), size_t(24));
	track->receive();
	CHECK_EQ(track->availableAmount(), size_t(8));
}

TEST(Track, isOpen) {
	auto track = makeTrack();
	CHECK(!track->isOpen());
	track->open(nullptr); // a null transport does not make the track usable
	CHECK(!track->isOpen());
}

TEST(Track, isClosed) {
	auto track = makeTrack();
	CHECK(!track->isClosed());
	track->close();
	CHECK(track->isClosed());
}

TEST(Track, maxMessageSize) {
	// Without a PeerConnection, the default MTU minus SRTP/UDP/IPv6 overhead
	CHECK_EQ(makeTrack()->maxMessageSize(), size_t(RTC_DEFAULT_MTU - 12 - 8 - 40));
}

TEST(Track, open) {
	auto track = makeTrack();
	int opened = 0;
	track->openCallback = [&]() { ++opened; };
	track->incoming(rtp());
	std::vector<message_variant> received;
	track->messageCallback = [&](message_variant m) { received.push_back(std::move(m)); };
	CHECK(received.empty());
	track->open(nullptr);
	CHECK_EQ(opened, 1);
	CHECK_EQ(received.size(), size_t(1)); // pending messages flushed on open
}

TEST(Track, open_afterClose) {
	auto track = makeTrack();
	track->close();
	int opened = 0;
	track->openCallback = [&]() { ++opened; };
	track->open(nullptr);
	CHECK_EQ(opened, 0);
}

TEST(Track, incoming) {
	auto track = makeTrack();
	int available = 0;
	track->availableCallback = [&]() { ++available; };
	track->incoming(nullptr);
	track->incoming(rtp());
	track->incoming(rtp());
	CHECK_EQ(available, 1);
	CHECK_EQ(track->availableAmount(), size_t(32));
}

TEST(Track, incoming_badDirection) {
	for (auto direction : {Direction::SendOnly, Direction::Inactive}) {
		auto track = makeTrack(direction);
		track->messageCallback = nullptr;
		track->incoming(rtp()); // media in a non-receiving direction is dropped
		CHECK_EQ(track->availableAmount(), size_t(0));
		auto control = rtcp();
		control->type = Message::Control;
		track->incoming(control); // control is always accepted
		CHECK_EQ(track->availableAmount(), size_t(8));
	}
}

TEST(Track, incoming_handlerTransforms) {
	auto track = makeTrack();
	auto handler = std::make_shared<RecordingHandler>();
	track->setMediaHandler(handler);
	handler->duplicateIncoming = true;
	track->incoming(rtp());
	CHECK_EQ(handler->incomingCalls, 1);
	CHECK_EQ(track->availableAmount(), size_t(32));

	handler->duplicateIncoming = false;
	handler->dropIncoming = true;
	track->incoming(rtp());
	CHECK_EQ(track->availableAmount(), size_t(32));
}

TEST(Track, incoming_handlerThrows) {
	auto track = makeTrack();
	auto handler = std::make_shared<RecordingHandler>();
	handler->throwIncoming = true;
	track->setMediaHandler(handler);
	CHECK_NOTHROW(track->incoming(rtp()));
	CHECK_EQ(track->availableAmount(), size_t(0));
}

TEST(Track, incoming_handlerSendNotOpen) {
	auto track = makeTrack();
	auto handler = std::make_shared<RecordingHandler>();
	handler->sendOnIncoming = true;
	track->setMediaHandler(handler);
	// Sending from the handler fails as the track is not open: the exception is contained
	CHECK_NOTHROW(track->incoming(rtp()));
	CHECK_EQ(track->availableAmount(), size_t(0));
}

TEST(Track, incoming_queueFullTailDrop) {
	auto track = makeTrack();
	for (size_t i = 0; i < RECV_QUEUE_LIMIT + 50; ++i)
		track->incoming(rtp()); // must never block
	CHECK_EQ(track->availableAmount(), RECV_QUEUE_LIMIT * 16);
	track->receive();
	track->incoming(rtp());
	CHECK_EQ(track->availableAmount(), RECV_QUEUE_LIMIT * 16);
}

TEST(Track, incoming_queueFullDropsRestOfBatch) {
	auto track = makeTrack();
	for (size_t i = 0; i < RECV_QUEUE_LIMIT - 1; ++i)
		track->incoming(rtp());
	auto handler = std::make_shared<RecordingHandler>();
	handler->duplicateIncoming = true;
	track->setMediaHandler(handler);
	track->incoming(rtp()); // two messages, room for one
	CHECK_EQ(track->availableAmount(), RECV_QUEUE_LIMIT * 16);
}

TEST(Track, outgoing) {
	auto track = makeTrack();
	// No transport: the track is not open
	CHECK_THROWS_AS(track->outgoing(rtp()), std::runtime_error);
}

TEST(Track, outgoing_badDirection) {
	for (auto direction : {Direction::RecvOnly, Direction::Inactive}) {
		auto track = makeTrack(direction);
		CHECK(!track->outgoing(rtp())); // media is refused
		// RTCP without a handler is considered control and goes through to the transport
		CHECK_THROWS_AS(track->outgoing(rtcp()), std::runtime_error);
	}
}

TEST(Track, outgoing_withHandler) {
	auto track = makeTrack();
	auto handler = std::make_shared<RecordingHandler>();
	track->setMediaHandler(handler);
	handler->dropOutgoing = true;
	CHECK(!track->outgoing(rtp())); // nothing left to send
	CHECK_EQ(handler->outgoingCalls, 1);
	handler->dropOutgoing = false;
	CHECK_THROWS_AS(track->outgoing(rtp()), std::runtime_error);
}

TEST(Track, outgoing_handlerSendNotOpen) {
	auto track = makeTrack();
	auto handler = std::make_shared<RecordingHandler>();
	handler->sendOnOutgoing = true;
	handler->dropOutgoing = true;
	track->setMediaHandler(handler);
	// Unlike incoming(), an exception from the send callback propagates to the caller
	CHECK_THROWS_AS(track->outgoing(rtp()), std::runtime_error);
}

TEST(Track, outgoing_withHandlerRecvOnlyRtcpRefused) {
	auto track = makeTrack(Direction::RecvOnly);
	track->setMediaHandler(std::make_shared<RecordingHandler>());
	// With a handler, the message type is not adjusted, so RTCP is refused in recvonly
	CHECK(!track->outgoing(rtcp()));
}

TEST(Track, outgoing_shortMessages) {
	auto track = makeTrack(Direction::RecvOnly);
	CHECK(!track->outgoing(make_message(binary())));
	CHECK(!track->outgoing(make_message(binary(7, byte(0x80)))));
}

TEST(Track, transportSend) {
	auto track = makeTrack();
	CHECK_THROWS_AS(track->transportSend(rtp()), std::runtime_error);
}

TEST(Track, setMediaHandler) {
	auto track = makeTrack(Direction::SendRecv, "mid0");
	auto handler = std::make_shared<RecordingHandler>();
	track->setMediaHandler(handler);
	CHECK_EQ(handler->mediaCalls, 1);
	CHECK_EQ(handler->lastMid, string("mid0"));
	track->setMediaHandler(nullptr);
	CHECK(!track->getMediaHandler());
}

TEST(Track, getMediaHandler) {
	auto track = makeTrack();
	CHECK(!track->getMediaHandler());
	auto handler = std::make_shared<RecordingHandler>();
	track->setMediaHandler(handler);
	CHECK(track->getMediaHandler() == handler);
}

TEST(Track, flushPendingMessages) {
	auto track = makeTrack();
	std::vector<message_variant> messages;
	std::vector<uint32_t> frames;
	track->messageCallback = [&](message_variant m) { messages.push_back(std::move(m)); };
	track->frameCallback = [&](binary, FrameInfo info) { frames.push_back(info.timestamp); };

	track->incoming(rtp());
	track->incoming(make_message(binary(3), std::make_shared<FrameInfo>(1234)));
	track->flushPendingMessages(); // not open
	CHECK(messages.empty());
	CHECK(frames.empty());

	track->open(nullptr);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(frames, std::vector<uint32_t>{1234});
}

TEST(Track, flushPendingMessages_controlMessage) {
	auto track = makeTrack();
	track->open(nullptr);
	std::vector<message_variant> messages;
	track->messageCallback = [&](message_variant m) { messages.push_back(std::move(m)); };
	auto control = rtcp();
	control->type = Message::Control;
	track->incoming(control);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK_EQ(control->size(), size_t(8)); // copied, not moved from
}

TEST(Track, flushPendingMessages_frameWithoutFrameCallback) {
	auto track = makeTrack();
	track->open(nullptr);
	int messages = 0;
	track->messageCallback = [&](message_variant) { ++messages; };
	track->incoming(make_message(binary(3), std::make_shared<FrameInfo>(1)));
	// Current behavior: a frame is consumed and silently dropped when only onMessage is set
	CHECK_EQ(messages, 0);
	CHECK_EQ(track->availableAmount(), size_t(0));
}

TEST(Track, flushPendingMessages_callbacksThrow) {
	auto track = makeTrack();
	track->open(nullptr);
	int calls = 0;
	track->messageCallback = [&](message_variant) {
		++calls;
		throw std::runtime_error("message");
	};
	track->frameCallback = [&](binary, FrameInfo) {
		++calls;
		throw std::runtime_error("frame");
	};
	CHECK_NOTHROW(track->incoming(rtp()));
	CHECK_NOTHROW(track->incoming(make_message(binary(1), std::make_shared<FrameInfo>(1))));
	CHECK_EQ(calls, 2);
}

#endif
