/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/mediahandler.hpp"

using namespace rtc;

namespace {

// Records calls into a shared log and tags messages
class Recorder : public MediaHandler {
public:
	Recorder(string name, std::vector<string> &log) : mName(std::move(name)), mLog(log) {}

	void media(const Description::Media &desc) override {
		mLog.push_back(mName + ":media:" + desc.mid());
	}

	void incoming(message_vector &messages, const message_callback &send) override {
		mLog.push_back(mName + ":incoming");
		messages.push_back(make_message(binary{byte(mName[0])}));
		send(make_message(binary{byte('i')}));
	}

	void outgoing(message_vector &messages, const message_callback &) override {
		mLog.push_back(mName + ":outgoing");
		messages.push_back(make_message(binary{byte(mName[0])}));
	}

private:
	string mName;
	std::vector<string> &mLog;
};

// Answers keyframe and bitrate requests itself
class Responder final : public MediaHandler {
public:
	std::vector<SSRC> lastTargets;
	bool lastRetransmit = false;
	unsigned int lastBitrate = 0;

	bool requestKeyframe(const std::vector<SSRC> &targetSSRCs, bool retransmit,
	                     const message_callback &) override {
		lastTargets = targetSSRCs;
		lastRetransmit = retransmit;
		return true;
	}

	bool requestBitrate(unsigned int bitrate, const message_callback &) override {
		lastBitrate = bitrate;
		return true;
	}
};

const message_callback noSend = [](message_ptr) {};

} // namespace

TEST(MediaHandler, constructor) {
	auto handler = std::make_shared<MediaHandler>();
	CHECK(handler->next() == nullptr);
	CHECK(handler->last() == handler);
}

TEST(MediaHandler, destructor) {
	auto first = std::make_shared<MediaHandler>();
	auto second = std::make_shared<MediaHandler>();
	first->setNext(second);
	std::weak_ptr<MediaHandler> weakSecond = second;
	second.reset();
	CHECK(!weakSecond.expired()); // owned by the chain
	first.reset();
	CHECK(weakSecond.expired());
}

TEST(MediaHandler, addToChain) {
	auto a = std::make_shared<MediaHandler>();
	auto b = std::make_shared<MediaHandler>();
	auto c = std::make_shared<MediaHandler>();
	a->addToChain(b);
	a->addToChain(c); // appended at the end, not after a
	CHECK(a->next() == b);
	CHECK(b->next() == c);
	CHECK(c->next() == nullptr);
}

TEST(MediaHandler, setNext) {
	auto a = std::make_shared<MediaHandler>();
	auto b = std::make_shared<MediaHandler>();
	auto c = std::make_shared<MediaHandler>();
	a->setNext(b);
	b->setNext(c);
	a->setNext(c); // replaces, dropping b from the chain
	CHECK(a->next() == c);
	a->setNext(nullptr);
	CHECK(a->next() == nullptr);
}

TEST(MediaHandler, next) {
	auto a = std::make_shared<MediaHandler>();
	auto b = std::make_shared<MediaHandler>();
	a->setNext(b);
	shared_ptr<const MediaHandler> constA = a;
	CHECK(constA->next() == b);
	CHECK(a->next() == b);
	CHECK(b->next() == nullptr);
}

TEST(MediaHandler, last) {
	auto a = std::make_shared<MediaHandler>();
	auto b = std::make_shared<MediaHandler>();
	auto c = std::make_shared<MediaHandler>();
	a->addToChain(b);
	a->addToChain(c);
	CHECK(a->last() == c);
	CHECK(b->last() == c);
	CHECK(c->last() == c);
	shared_ptr<const MediaHandler> constA = a;
	CHECK(constA->last() == c);
	shared_ptr<const MediaHandler> constC = c;
	CHECK(constC->last() == c);
}

TEST(MediaHandler, requestKeyframe) {
	auto a = std::make_shared<MediaHandler>();
	CHECK(!a->requestKeyframe({1}, false, noSend)); // no handler answers

	auto responder = std::make_shared<Responder>();
	a->addToChain(std::make_shared<MediaHandler>());
	a->addToChain(responder);
	CHECK(a->requestKeyframe({7, 8}, true, noSend));
	CHECK_EQ(responder->lastTargets, (std::vector<SSRC>{7, 8}));
	CHECK(responder->lastRetransmit);
}

TEST(MediaHandler, requestBitrate) {
	auto a = std::make_shared<MediaHandler>();
	CHECK(!a->requestBitrate(1000, noSend));
	auto responder = std::make_shared<Responder>();
	a->setNext(responder);
	CHECK(a->requestBitrate(250000, noSend));
	CHECK_EQ(responder->lastBitrate, 250000u);
}

TEST(MediaHandler, mediaChain) {
	std::vector<string> log;
	auto a = std::make_shared<Recorder>("a", log);
	auto b = std::make_shared<Recorder>("b", log);
	a->addToChain(b);
	Description::Video video("cam");
	a->mediaChain(video);
	CHECK_EQ(log, (std::vector<string>{"a:media:cam", "b:media:cam"}));
}

TEST(MediaHandler, incomingChain) {
	std::vector<string> log;
	auto a = std::make_shared<Recorder>("a", log);
	auto b = std::make_shared<Recorder>("b", log);
	auto c = std::make_shared<Recorder>("c", log);
	a->addToChain(b);
	a->addToChain(c);
	message_vector messages;
	int sent = 0;
	a->incomingChain(messages, [&](message_ptr) { ++sent; });
	// Incoming traffic flows from the end of the chain to the front
	CHECK_EQ(log, (std::vector<string>{"c:incoming", "b:incoming", "a:incoming"}));
	CHECK_EQ(messages.size(), size_t(3));
	CHECK_EQ((*messages[0])[0], byte('c'));
	CHECK_EQ((*messages[2])[0], byte('a'));
	CHECK_EQ(sent, 3);
}

TEST(MediaHandler, outgoingChain) {
	std::vector<string> log;
	auto a = std::make_shared<Recorder>("a", log);
	auto b = std::make_shared<Recorder>("b", log);
	a->addToChain(b);
	message_vector messages;
	a->outgoingChain(messages, noSend);
	CHECK_EQ(log, (std::vector<string>{"a:outgoing", "b:outgoing"}));
	CHECK_EQ(messages.size(), size_t(2));
	CHECK_EQ((*messages[0])[0], byte('a'));
	CHECK_EQ((*messages[1])[0], byte('b'));
}

TEST(MediaHandler, outgoingChain_defaultHandlersPassThrough) {
	auto a = std::make_shared<MediaHandler>();
	a->addToChain(std::make_shared<MediaHandler>());
	auto message = make_message(binary{byte(1)});
	message_vector messages = {message};
	a->outgoingChain(messages, noSend);
	a->incomingChain(messages, noSend);
	CHECK_EQ(messages.size(), size_t(1));
	CHECK(messages[0] == message);
}
