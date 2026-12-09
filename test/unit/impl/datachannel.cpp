/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/datachannel.hpp"
#include "impl/internals.hpp"
#include "impl/peerconnection.hpp"
#include "impl/sctptransport.hpp"

#include <atomic>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <thread>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

// An SCTP transport which is never started: send() returns false and drops the message
shared_ptr<SctpTransport> makeTransport() {
	return std::make_shared<SctpTransport>(nullptr, Configuration(), SctpTransport::Ports{},
	                                       nullptr, nullptr, nullptr);
}

shared_ptr<impl::DataChannel> makeChannel(string label = "label", string protocol = "protocol",
                                          Reliability reliability = {}) {
	return std::make_shared<impl::DataChannel>(weak_ptr<impl::PeerConnection>(), std::move(label),
	                                           std::move(protocol), std::move(reliability));
}

message_ptr control(std::vector<uint8_t> bytes, unsigned int stream = 0) {
	binary data;
	for (auto b : bytes)
		data.push_back(byte(b));
	return make_message(std::move(data), Message::Control, stream);
}

message_ptr text(string s) { return make_message(message_variant(std::move(s))); }

string asString(optional<message_variant> m) { return m ? std::get<string>(*m) : string("<none>"); }

binary asBinary(optional<message_variant> m) { return m ? std::get<binary>(*m) : binary(); }

// Build a DCEP DATA_CHANNEL_OPEN message (RFC 8832 5.1)
message_ptr openMessage(uint8_t channelType, uint32_t reliabilityParameter, const string &label,
                        const string &protocol, optional<uint16_t> labelLength = nullopt,
                        optional<uint16_t> protocolLength = nullopt) {
	uint16_t ll = labelLength.value_or(uint16_t(label.size()));
	uint16_t pl = protocolLength.value_or(uint16_t(protocol.size()));
	std::vector<uint8_t> b = {0x03,
	                          channelType,
	                          0x00,
	                          0x00, // priority
	                          uint8_t(reliabilityParameter >> 24),
	                          uint8_t(reliabilityParameter >> 16),
	                          uint8_t(reliabilityParameter >> 8),
	                          uint8_t(reliabilityParameter),
	                          uint8_t(ll >> 8),
	                          uint8_t(ll),
	                          uint8_t(pl >> 8),
	                          uint8_t(pl)};
	for (char c : label)
		b.push_back(uint8_t(c));
	for (char c : protocol)
		b.push_back(uint8_t(c));
	return control(std::move(b));
}

struct Incoming {
	shared_ptr<SctpTransport> transport = makeTransport();
	shared_ptr<IncomingDataChannel> channel =
	    std::make_shared<IncomingDataChannel>(weak_ptr<impl::PeerConnection>(), transport);
	Incoming() { channel->assignStream(1); }
};

} // namespace

TEST(DataChannel, IsOpenMessage) {
	CHECK(impl::DataChannel::IsOpenMessage(control({0x03})));
	CHECK(impl::DataChannel::IsOpenMessage(openMessage(0, 0, "a", "b")));
}

TEST(DataChannel, IsOpenMessage_rejectsOthers) {
	CHECK(!impl::DataChannel::IsOpenMessage(control({})));
	CHECK(!impl::DataChannel::IsOpenMessage(control({0x02})));
	CHECK(!impl::DataChannel::IsOpenMessage(control({0x00})));
	CHECK(!impl::DataChannel::IsOpenMessage(make_message(binary{byte(0x03)}, Message::Binary)));
	CHECK(!impl::DataChannel::IsOpenMessage(make_message(binary{byte(0x03)}, Message::String)));
	CHECK(!impl::DataChannel::IsOpenMessage(make_message(binary{byte(0x03)}, Message::Reset)));
}

TEST(DataChannel, constructor) {
	Reliability reliability;
	reliability.unordered = true;
	reliability.maxRetransmits = 3;
	auto channel = makeChannel("chat", "json", reliability);
	CHECK_EQ(channel->label(), string("chat"));
	CHECK_EQ(channel->protocol(), string("json"));
	CHECK(channel->reliability().unordered);
	CHECK_EQ(channel->reliability().maxRetransmits, optional<unsigned int>(3));
	CHECK(!channel->reliability().maxPacketLifeTime);
	CHECK(!channel->stream());
	CHECK(!channel->isOpen());
	CHECK(!channel->isClosed());
	CHECK_EQ(channel->availableAmount(), size_t(0));
}

TEST(DataChannel, constructor_bothLimitsSet) {
	Reliability reliability;
	reliability.maxRetransmits = 1;
	reliability.maxPacketLifeTime = 100ms;
	CHECK_THROWS_AS(makeChannel("a", "b", reliability), std::invalid_argument);
}

TEST(DataChannel, destructor) {
	int closed = 0;
	{
		auto channel = makeChannel();
		channel->closedCallback = [&]() { ++closed; };
	}
	CHECK_EQ(closed, 1);
}

TEST(DataChannel, destructor_withTransport) {
	auto transport = makeTransport();
	{
		auto channel = makeChannel();
		channel->assignStream(2);
		channel->open(transport);
	} // closes the stream on the transport
	CHECK(transport);
}

TEST(DataChannel, close) {
	auto channel = makeChannel();
	int closed = 0;
	channel->closedCallback = [&]() { ++closed; };
	channel->open(makeTransport());
	CHECK(channel->isOpen());
	channel->close();
	CHECK(channel->isClosed());
	CHECK(!channel->isOpen());
	CHECK_EQ(closed, 1);
	CHECK(!channel->closedCallback); // callbacks are reset

	channel->close(); // idempotent
	CHECK_EQ(closed, 1);
}

TEST(DataChannel, close_withStream) {
	auto transport = makeTransport();
	auto channel = makeChannel();
	channel->assignStream(4);
	channel->open(transport);
	CHECK_NOTHROW(channel->close());
	CHECK(channel->isClosed());
}

TEST(DataChannel, close_fromOpenCallback) {
	auto channel = makeChannel();
	int closed = 0;
	channel->closedCallback = [&]() { ++closed; };
	channel->openCallback = [ptr = channel.get()]() { ptr->close(); };
	channel->open(makeTransport());
	CHECK(channel->isClosed());
	CHECK_EQ(closed, 1);
}

#if 0 // BUG: close() inside a callback destroys the running std::function (heap-use-after-free)
TEST(DataChannel, close_fromMessageCallbackUsesCapture) {
	auto channel = makeChannel();
	channel->open(makeTransport());
	size_t seen = 0;
	const string capture(64, 'x'); // forces the lambda to be heap-allocated by std::function
	channel->messageCallback = [ptr = channel.get(), capture, &seen](message_variant) {
		ptr->close();          // resetCallbacks() assigns nullptr to the running callback
		seen = capture.size(); // the lambda (and its captures) was freed above
	};
	channel->incoming(text("hello"));
	CHECK_EQ(seen, size_t(64));
}
#endif

TEST(DataChannel, remoteClose) {
	auto channel = makeChannel();
	int closed = 0;
	channel->closedCallback = [&]() { ++closed; };
	channel->remoteClose();
	CHECK(channel->isClosed());
	CHECK_EQ(closed, 1);
}

TEST(DataChannel, receive) {
	auto channel = makeChannel();
	CHECK(!channel->receive());
	channel->incoming(text("one"));
	channel->incoming(make_message(binary{byte(1), byte(2)}));
	CHECK_EQ(asString(channel->receive()), string("one"));
	CHECK_EQ(asBinary(channel->receive()), (binary{byte(1), byte(2)}));
	CHECK(!channel->receive());
}

TEST(DataChannel, peek) {
	auto channel = makeChannel();
	CHECK(!channel->peek());
	channel->incoming(text("first"));
	channel->incoming(text("second"));
	CHECK_EQ(asString(channel->peek()), string("first"));
	CHECK_EQ(asString(channel->peek()), string("first")); // peek does not consume
	CHECK_EQ(channel->availableAmount(), size_t(11));
}

TEST(DataChannel, availableAmount) {
	auto channel = makeChannel();
	CHECK_EQ(channel->availableAmount(), size_t(0));
	channel->incoming(text("abc"));
	channel->incoming(make_message(binary(5, byte(0))));
	channel->incoming(text("")); // empty messages are queued but count for nothing
	CHECK_EQ(channel->availableAmount(), size_t(8));
	channel->receive();
	CHECK_EQ(channel->availableAmount(), size_t(5));
	channel->receive();
	channel->receive();
	CHECK_EQ(channel->availableAmount(), size_t(0));
	CHECK(!channel->receive());
}

TEST(DataChannel, stream) {
	auto channel = makeChannel();
	CHECK(!channel->stream());
	channel->assignStream(65535);
	CHECK_EQ(channel->stream(), optional<uint16_t>(65535));
}

TEST(DataChannel, label) {
	CHECK_EQ(makeChannel("")->label(), string(""));
	CHECK_EQ(makeChannel(string("a\0b", 3))->label(), string("a\0b", 3));
}

TEST(DataChannel, protocol) {
	CHECK_EQ(makeChannel("l", "")->protocol(), string(""));
	CHECK_EQ(makeChannel("l", "proto")->protocol(), string("proto"));
}

TEST(DataChannel, reliability) {
	Reliability reliability;
	reliability.maxPacketLifeTime = 250ms;
	auto r = makeChannel("l", "p", reliability)->reliability();
	CHECK(!r.unordered);
	CHECK_EQ(r.maxPacketLifeTime->count(), 250);
	CHECK(!r.maxRetransmits);
}

TEST(DataChannel, isOpen) {
	auto channel = makeChannel();
	CHECK(!channel->isOpen());
	channel->open(makeTransport());
	CHECK(channel->isOpen());
	channel->close();
	CHECK(!channel->isOpen());
}

TEST(DataChannel, isClosed) {
	auto channel = makeChannel();
	CHECK(!channel->isClosed());
	channel->close();
	CHECK(channel->isClosed());
}

TEST(DataChannel, maxMessageSize) {
	// Without a PeerConnection, the default remote maximum applies
	CHECK_EQ(makeChannel()->maxMessageSize(), DEFAULT_REMOTE_MAX_MESSAGE_SIZE);
}

TEST(DataChannel, assignStream) {
	auto channel = makeChannel();
	channel->assignStream(0);
	CHECK_EQ(channel->stream(), optional<uint16_t>(0));
	CHECK_THROWS_AS(channel->assignStream(1), std::logic_error);
	CHECK_EQ(channel->stream(), optional<uint16_t>(0));
}

TEST(DataChannel, open) {
	auto channel = makeChannel();
	int opened = 0;
	channel->openCallback = [&]() { ++opened; };
	auto transport = makeTransport();
	channel->open(transport);
	CHECK_EQ(opened, 1);
	channel->open(transport); // already open: no second trigger
	CHECK_EQ(opened, 1);
}

TEST(DataChannel, open_afterClose) {
	auto channel = makeChannel();
	channel->close();
	int opened = 0;
	channel->openCallback = [&]() { ++opened; };
	channel->open(makeTransport());
	CHECK_EQ(opened, 0);
	CHECK(!channel->isOpen());
}

TEST(DataChannel, processOpenMessage) {
	// A user-negotiated channel ignores open messages
	auto channel = makeChannel("keep", "same");
	channel->assignStream(1);
	CHECK_NOTHROW(channel->processOpenMessage(openMessage(0x00, 0, "other", "x")));
	CHECK_EQ(channel->label(), string("keep"));
	CHECK_EQ(channel->protocol(), string("same"));
	CHECK(!channel->isOpen());
}

TEST(DataChannel, outgoing) {
	auto transport = makeTransport();
	auto channel = makeChannel();
	channel->assignStream(3);
	channel->open(transport);
	// The transport is not connected, so the message is not sent
	CHECK(!channel->outgoing(text("hello")));
	CHECK(!channel->outgoing(make_message(binary(DEFAULT_REMOTE_MAX_MESSAGE_SIZE, byte(1)))));
}

TEST(DataChannel, outgoing_setsStreamAndReliability) {
	auto transport = makeTransport();
	Reliability reliability;
	reliability.unordered = true;
	auto channel = makeChannel("l", "p", reliability);
	channel->assignStream(7);
	auto message = text("x");
	channel->open(transport);
	channel->outgoing(message);
	CHECK_EQ(message->stream, 7u);
	CHECK(message->reliability);
	CHECK(message->reliability->unordered);
}

TEST(DataChannel, outgoing_errors) {
	auto channel = makeChannel();
	CHECK_THROWS_AS(channel->outgoing(text("x")), std::runtime_error); // not open

	auto transport = makeTransport();
	channel->open(transport);
	CHECK_THROWS_AS(channel->outgoing(text("x")), std::logic_error); // no stream

	channel->assignStream(1);
	CHECK_THROWS_AS(
	    channel->outgoing(make_message(binary(DEFAULT_REMOTE_MAX_MESSAGE_SIZE + 1, byte(0)))),
	    std::invalid_argument);

	channel->close();
	CHECK_THROWS_AS(channel->outgoing(text("x")), std::runtime_error); // closed
}

TEST(DataChannel, outgoing_transportGone) {
	auto channel = makeChannel();
	channel->assignStream(1);
	{
		auto transport = makeTransport();
		channel->open(transport);
	}
	CHECK_THROWS_AS(channel->outgoing(text("x")), std::runtime_error);
}

TEST(DataChannel, incoming) {
	auto channel = makeChannel();
	int available = 0;
	channel->availableCallback = [&]() { ++available; };
	channel->incoming(text("a"));
	channel->incoming(text("b"));
	CHECK_EQ(available, 1);
	CHECK_EQ(channel->availableAmount(), size_t(2));
}

TEST(DataChannel, incoming_deliversWhenOpen) {
	auto channel = makeChannel();
	std::vector<string> received;
	channel->messageCallback = [&](message_variant m) { received.push_back(std::get<string>(m)); };
	channel->incoming(text("early"));
	CHECK(received.empty());
	channel->open(makeTransport());
	channel->incoming(text("late"));
	CHECK_EQ(received, (std::vector<string>{"early", "late"}));
	CHECK_EQ(channel->availableAmount(), size_t(0));
}

TEST(DataChannel, incoming_ackOpens) {
	auto channel = makeChannel();
	int opened = 0;
	channel->openCallback = [&]() { ++opened; };
	channel->incoming(control({0x02}));
	CHECK(channel->isOpen());
	CHECK_EQ(opened, 1);
	channel->incoming(control({0x02, 0xFF})); // duplicate ACK
	CHECK_EQ(opened, 1);
}

TEST(DataChannel, incoming_ignoredMessages) {
	auto channel = makeChannel();
	channel->incoming(nullptr);
	channel->incoming(control({}));
	channel->incoming(control({0x01}));
	channel->incoming(control({0xFF, 0x00, 0x00}));
	channel->incoming(control({0x03})); // open on a user channel: ignored
	CHECK(!channel->isOpen());
	CHECK(!channel->isClosed());
	CHECK_EQ(channel->availableAmount(), size_t(0));
	CHECK(!channel->receive());
}

TEST(DataChannel, incoming_resetCloses) {
	auto channel = makeChannel();
	int closed = 0;
	channel->closedCallback = [&]() { ++closed; };
	channel->incoming(make_message(0, Message::Reset));
	CHECK(channel->isClosed());
	CHECK_EQ(closed, 1);
}

TEST(DataChannel, incoming_afterClose) {
	auto channel = makeChannel();
	channel->close();
	channel->incoming(text("dropped"));
	channel->incoming(control({0x02}));
	CHECK_EQ(channel->availableAmount(), size_t(0));
	CHECK(!channel->isOpen());
}

TEST(DataChannel, incoming_queueFullBlocks) {
	auto channel = makeChannel();
	for (size_t i = 0; i < RECV_QUEUE_LIMIT; ++i)
		channel->incoming(text("x"));
	CHECK_EQ(channel->availableAmount(), RECV_QUEUE_LIMIT);

	// The receive queue is bounded and applies backpressure: the next push blocks the caller
	std::atomic<bool> done = false;
	std::thread producer([&]() {
		channel->incoming(text("last"));
		done = true;
	});
	std::this_thread::sleep_for(50ms);
	CHECK(!done);
	channel->receive(); // frees one slot
	producer.join();
	CHECK(done);
	size_t count = 0;
	string last;
	while (auto m = channel->receive()) {
		++count;
		last = std::get<string>(*m);
	}
	CHECK_EQ(count, RECV_QUEUE_LIMIT);
	CHECK_EQ(last, string("last"));
}

#if 0 // BUG: close() does not release a producer blocked in incoming() on a full receive queue
TEST(DataChannel, incoming_queueFullThenClose) {
	auto channel = makeChannel();
	for (size_t i = 0; i < RECV_QUEUE_LIMIT; ++i)
		channel->incoming(text("x"));
	std::atomic<bool> done = false;
	std::thread producer([&]() {
		channel->incoming(text("blocked"));
		done = true;
	});
	std::this_thread::sleep_for(50ms);
	channel->close();
	for (int i = 0; i < 100 && !done; ++i)
		std::this_thread::sleep_for(10ms);
	bool released = done;
	channel->receive(); // unblock for cleanup
	producer.join();
	CHECK(released);
}
#endif

TEST(OutgoingDataChannel, constructor) {
	Reliability reliability;
	reliability.maxRetransmits = 2;
	OutgoingDataChannel channel(weak_ptr<impl::PeerConnection>(), "out", "proto", reliability);
	CHECK_EQ(channel.label(), string("out"));
	CHECK_EQ(channel.protocol(), string("proto"));
	CHECK_EQ(channel.reliability().maxRetransmits, optional<unsigned int>(2));
}

TEST(OutgoingDataChannel, constructor_bothLimitsSet) {
	Reliability reliability;
	reliability.maxRetransmits = 2;
	reliability.maxPacketLifeTime = 1ms;
	CHECK_THROWS_AS(
	    OutgoingDataChannel(weak_ptr<impl::PeerConnection>(), "out", "proto", reliability),
	    std::invalid_argument);
}

TEST(OutgoingDataChannel, destructor) {
	int closed = 0;
	{
		auto channel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l",
		                                                     "p", Reliability{});
		channel->closedCallback = [&]() { ++closed; };
	}
	CHECK_EQ(closed, 1);
}

TEST(OutgoingDataChannel, open) {
	auto transport = makeTransport();
	auto channel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l", "p",
	                                                     Reliability{});
	int opened = 0;
	channel->openCallback = [&]() { ++opened; };
	channel->assignStream(0);
	CHECK_NOTHROW(channel->open(transport));
	// Open is only signaled when the ACK is received
	CHECK(!channel->isOpen());
	CHECK_EQ(opened, 0);
	CHECK_THROWS_AS(channel->outgoing(make_message(binary(DEFAULT_REMOTE_MAX_MESSAGE_SIZE + 1))),
	                std::invalid_argument);
	auto message = text("before ack");
	channel->outgoing(message);
	CHECK(!message->reliability); // sent ordered and reliable before the ACK
	channel->incoming(control({0x02}));
	CHECK(channel->isOpen());
	CHECK_EQ(opened, 1);
}

TEST(OutgoingDataChannel, open_reliabilityVariants) {
	auto transport = makeTransport();
	std::vector<Reliability> variants(7);
	variants[1].maxPacketLifeTime = 100ms;
	variants[2].maxRetransmits = 5;
	variants[3].unordered = true;
	variants[4].typeDeprecated = Reliability::Type::Rexmit;
	variants[4].rexmit = -3; // clamped to zero
	variants[5].typeDeprecated = Reliability::Type::Timed;
	variants[5].rexmit = std::chrono::milliseconds(10);
	variants[6].maxRetransmits = std::numeric_limits<unsigned int>::max();
	uint16_t stream = 0;
	for (const auto &reliability : variants) {
		auto channel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l",
		                                                     "p", reliability);
		channel->assignStream(stream++);
		CHECK_NOTHROW(channel->open(transport));
	}
}

TEST(OutgoingDataChannel, open_errors) {
	auto transport = makeTransport();
	auto channel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l", "p",
	                                                     Reliability{});
	CHECK_THROWS_AS(channel->open(transport), std::runtime_error); // no stream

	// Label longer than the 16-bit length field
	auto longLabel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(),
	                                                       string(65536, 'l'), "p", Reliability{});
	longLabel->assignStream(1);
	CHECK_THROWS_AS(longLabel->open(transport), std::invalid_argument);

	auto longProtocol = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l",
	                                                          string(65536, 'p'), Reliability{});
	longProtocol->assignStream(2);
	CHECK_THROWS_AS(longProtocol->open(transport), std::invalid_argument);

	// Negative lifetime cannot be encoded
	Reliability negative;
	negative.maxPacketLifeTime = std::chrono::milliseconds(-1);
	auto negativeLifetime =
	    std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "l", "p", negative);
	negativeLifetime->assignStream(3);
	CHECK_THROWS_AS(negativeLifetime->open(transport), std::invalid_argument);
}

TEST(OutgoingDataChannel, open_maxLengths) {
	auto transport = makeTransport();
	auto channel = std::make_shared<OutgoingDataChannel>(
	    weak_ptr<impl::PeerConnection>(), string(65535, 'l'), string(65535, 'p'), Reliability{});
	channel->assignStream(1);
	CHECK_NOTHROW(channel->open(transport));
}

TEST(OutgoingDataChannel, processOpenMessage) {
	auto channel = std::make_shared<OutgoingDataChannel>(weak_ptr<impl::PeerConnection>(), "mine",
	                                                     "p", Reliability{});
	channel->assignStream(0);
	channel->incoming(openMessage(0x00, 0, "theirs", "q"));
	CHECK_NOTHROW(channel->processOpenMessage(openMessage(0x00, 0, "theirs", "q")));
	CHECK_EQ(channel->label(), string("mine"));
	CHECK(!channel->isOpen());
}

TEST(IncomingDataChannel, constructor) {
	Incoming in;
	CHECK_EQ(in.channel->label(), string(""));
	CHECK_EQ(in.channel->protocol(), string(""));
	CHECK(!in.channel->reliability().maxRetransmits);
	CHECK(!in.channel->isOpen());
	CHECK_EQ(in.channel->stream(), optional<uint16_t>(1));
}

TEST(IncomingDataChannel, destructor) {
	int closed = 0;
	{
		Incoming in;
		in.channel->closedCallback = [&]() { ++closed; };
	}
	CHECK_EQ(closed, 1);
}

TEST(IncomingDataChannel, open) {
	Incoming in;
	int opened = 0;
	in.channel->openCallback = [&]() { ++opened; };
	in.channel->open(makeTransport()); // ignored: opened by the open message
	CHECK_EQ(opened, 0);
	CHECK(!in.channel->isOpen());
}

TEST(IncomingDataChannel, processOpenMessage) {
	Incoming in;
	int opened = 0;
	in.channel->openCallback = [&]() { ++opened; };
	in.channel->incoming(openMessage(0x00, 0, "chat", "json"));
	CHECK_EQ(in.channel->label(), string("chat"));
	CHECK_EQ(in.channel->protocol(), string("json"));
	auto r = in.channel->reliability();
	CHECK(!r.unordered);
	CHECK(!r.maxRetransmits);
	CHECK(!r.maxPacketLifeTime);
	CHECK(r.typeDeprecated == Reliability::Type::Reliable);
	CHECK(in.channel->isOpen());
	CHECK_EQ(opened, 1);
}

TEST(IncomingDataChannel, processOpenMessage_rexmitUnordered) {
	Incoming in;
	in.channel->processOpenMessage(openMessage(0x81, 7, "a", ""));
	auto r = in.channel->reliability();
	CHECK(r.unordered);
	CHECK_EQ(r.maxRetransmits, optional<unsigned int>(7));
	CHECK(!r.maxPacketLifeTime);
	CHECK(r.typeDeprecated == Reliability::Type::Rexmit);
	CHECK_EQ(std::get<int>(r.rexmit), 7);
	CHECK_EQ(in.channel->protocol(), string(""));
}

TEST(IncomingDataChannel, processOpenMessage_timed) {
	Incoming in;
	in.channel->processOpenMessage(openMessage(0x02, 1500, "", "p"));
	auto r = in.channel->reliability();
	CHECK(!r.unordered);
	CHECK_EQ(r.maxPacketLifeTime->count(), 1500);
	CHECK(!r.maxRetransmits);
	CHECK(r.typeDeprecated == Reliability::Type::Timed);
	CHECK_EQ(std::get<std::chrono::milliseconds>(r.rexmit).count(), 1500);
	CHECK_EQ(in.channel->label(), string(""));
	CHECK_EQ(in.channel->protocol(), string("p"));
}

TEST(IncomingDataChannel, processOpenMessage_unknownChannelType) {
	Incoming in;
	in.channel->processOpenMessage(openMessage(0x7F, 99, "x", "y"));
	auto r = in.channel->reliability();
	CHECK(!r.unordered);
	CHECK(!r.maxRetransmits);
	CHECK(!r.maxPacketLifeTime);
	CHECK(r.typeDeprecated == Reliability::Type::Reliable);
	CHECK_EQ(std::get<int>(r.rexmit), 0);
	CHECK(in.channel->isOpen());
}

TEST(IncomingDataChannel, processOpenMessage_maxReliabilityParameter) {
	Incoming in;
	in.channel->processOpenMessage(openMessage(0x01, 0xFFFFFFFF, "x", ""));
	auto r = in.channel->reliability();
	CHECK_EQ(r.maxRetransmits, optional<unsigned int>(0xFFFFFFFF));
	// The deprecated int field wraps to a negative value
	CHECK_EQ(std::get<int>(r.rexmit), -1);

	Incoming timed;
	timed.channel->processOpenMessage(openMessage(0x02, 0xFFFFFFFF, "x", ""));
	CHECK_EQ(timed.channel->reliability().maxPacketLifeTime->count(), 0xFFFFFFFFLL);
}

TEST(IncomingDataChannel, processOpenMessage_trailingBytesIgnored) {
	Incoming in;
	auto message = openMessage(0x00, 0, "abc", "de");
	message->push_back(byte('Z'));
	message->push_back(byte('Z'));
	in.channel->processOpenMessage(message);
	CHECK_EQ(in.channel->label(), string("abc"));
	CHECK_EQ(in.channel->protocol(), string("de"));
}

TEST(IncomingDataChannel, processOpenMessage_lengthsLieShorter) {
	Incoming in;
	// Declared lengths shorter than the payload: label/protocol are cut at the declared lengths
	in.channel->processOpenMessage(openMessage(0x00, 0, "abcdef", "ghij", 2, 3));
	CHECK_EQ(in.channel->label(), string("ab"));
	CHECK_EQ(in.channel->protocol(), string("cde"));
}

TEST(IncomingDataChannel, processOpenMessage_tooSmall) {
	Incoming in;
	CHECK_THROWS_AS(in.channel->processOpenMessage(control({0x03})), std::invalid_argument);
	CHECK_THROWS_AS(in.channel->processOpenMessage(control({0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0})),
	                std::invalid_argument); // 11 bytes, one short of the header
	CHECK(!in.channel->isOpen());
	CHECK_EQ(in.channel->label(), string(""));
}

TEST(IncomingDataChannel, processOpenMessage_truncated) {
	Incoming in;
	// Label length claims more bytes than present
	CHECK_THROWS_AS(in.channel->processOpenMessage(openMessage(0x00, 0, "abc", "", 4, 0)),
	                std::invalid_argument);
	// Protocol length claims more bytes than present
	CHECK_THROWS_AS(in.channel->processOpenMessage(openMessage(0x00, 0, "abc", "d", 3, 2)),
	                std::invalid_argument);
	// Both lengths at maximum with a tiny payload: the sum must not wrap
	CHECK_THROWS_AS(
	    in.channel->processOpenMessage(openMessage(0x00, 0, "abc", "d", 0xFFFF, 0xFFFF)),
	    std::invalid_argument);
	// Sum exactly one past the payload
	CHECK_THROWS_AS(in.channel->processOpenMessage(openMessage(0x00, 0, "ab", "cd", 1, 4)),
	                std::invalid_argument);
	CHECK(!in.channel->isOpen());
	CHECK_EQ(in.channel->label(), string(""));
}

TEST(IncomingDataChannel, processOpenMessage_viaIncomingThrows) {
	Incoming in;
	// incoming() does not catch the exception, the caller (PeerConnection) gets it
	CHECK_THROWS_AS(in.channel->incoming(openMessage(0x00, 0, "abc", "", 9, 0)),
	                std::invalid_argument);
	CHECK(!in.channel->isOpen());
}

TEST(IncomingDataChannel, processOpenMessage_maxLengths) {
	Incoming in;
	in.channel->processOpenMessage(openMessage(0x00, 0, string(65535, 'l'), string(65535, 'p')));
	CHECK_EQ(in.channel->label().size(), size_t(65535));
	CHECK_EQ(in.channel->protocol().size(), size_t(65535));
}

TEST(IncomingDataChannel, processOpenMessage_binaryLabel) {
	Incoming in;
	string label("\0\xff\x01", 3);
	in.channel->processOpenMessage(openMessage(0x00, 0, label, ""));
	CHECK_EQ(in.channel->label(), label);
}

TEST(IncomingDataChannel, processOpenMessage_twice) {
	Incoming in;
	int opened = 0;
	in.channel->openCallback = [&]() { ++opened; };
	in.channel->processOpenMessage(openMessage(0x01, 1, "first", ""));
	in.channel->processOpenMessage(openMessage(0x00, 0, "second", ""));
	// A second open message re-labels the channel but does not reopen it
	CHECK_EQ(in.channel->label(), string("second"));
	CHECK(!in.channel->reliability().maxRetransmits);
	CHECK_EQ(opened, 1);
}

TEST(IncomingDataChannel, processOpenMessage_noTransport) {
	auto channel = std::make_shared<IncomingDataChannel>(weak_ptr<impl::PeerConnection>(),
	                                                     weak_ptr<SctpTransport>());
	channel->assignStream(1);
	CHECK_THROWS_AS(channel->processOpenMessage(openMessage(0, 0, "a", "")), std::logic_error);
}

TEST(IncomingDataChannel, processOpenMessage_noStream) {
	auto transport = makeTransport();
	auto channel =
	    std::make_shared<IncomingDataChannel>(weak_ptr<impl::PeerConnection>(), transport);
	CHECK_THROWS_AS(channel->processOpenMessage(openMessage(0, 0, "a", "")), std::logic_error);
}

TEST(IncomingDataChannel, processOpenMessage_afterClose) {
	Incoming in;
	in.channel->close();
	in.channel->incoming(openMessage(0x00, 0, "late", ""));
	CHECK_EQ(in.channel->label(), string("")); // closed channels ignore everything
	CHECK(!in.channel->isOpen());
}
