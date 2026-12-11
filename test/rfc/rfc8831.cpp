/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 8831: WebRTC Data Channels

#include "helpers/peers.hpp"

using namespace rtc;
using namespace std;
using namespace story;

namespace {

struct Received {
	mutex m;
	vector<message_variant> messages;
	void push(message_variant v) {
		lock_guard lock(m);
		messages.push_back(std::move(v));
	}
	size_t size() {
		lock_guard lock(m);
		return messages.size();
	}
	vector<message_variant> get() {
		lock_guard lock(m);
		return messages;
	}
};

// Opens a channel from peer 1 and returns both ends once they are open
pair<shared_ptr<DataChannel>, shared_ptr<DataChannel>>
openChannel(Peers &peers, const string &label, DataChannelInit init = {}) {
	auto remote = make_shared<shared_ptr<DataChannel>>();
	auto m = make_shared<mutex>();
	peers.pc2->onDataChannel([remote, m](shared_ptr<DataChannel> dc) {
		lock_guard lock(*m);
		*remote = dc;
	});
	auto local = peers.pc1->createDataChannel(label, init);
	waitFor([&] {
		lock_guard lock(*m);
		return *remote && (*remote)->isOpen() && local->isOpen();
	});
	lock_guard lock(*m);
	return {local, *remote};
}

} // namespace

TestResult test_rfc8831_channel_properties() {
	return run("RFC 8831", "A data channel opened on one side appears on the other with the same properties",
	           [](Story &s) {
		           Peers peers;
		           peers.create();

		           s.given("two connected peers");
		           s.when("peer 1 opens an unordered, partially reliable channel \"chat\" with protocol \"x-chat\"");
		           DataChannelInit init;
		           init.protocol = "x-chat";
		           init.reliability.unordered = true;
		           init.reliability.maxRetransmits = 3;
		           auto [local, remote] = openChannel(peers, "chat", init);

		           s.then("peer 2 announces the channel with the same label, protocol, stream and reliability");
		           s.expect(remote != nullptr, "6.4", "the remote peer is notified of the new data channel");
		           s.expect(remote->label() == "chat", "6.4", "the label is carried to the remote peer");
		           s.expect(remote->protocol() == "x-chat", "6.4", "the protocol is carried to the remote peer");
		           s.expect(local->id() == remote->id(), "6.4",
		                    "both ends use the same SCTP stream identifier");
		           auto r = remote->reliability();
		           s.expect(r.unordered, "6.4", "the unordered delivery setting is carried");
		           s.expect(r.maxRetransmits.has_value() && *r.maxRetransmits == 3, "6.4",
		                    "the partial reliability limit is carried");
	           });
}

TestResult test_rfc8831_message_types() {
	return run("RFC 8831", "Text, binary and empty messages keep their type and boundaries", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("an open data channel between two peers");
		auto [local, remote] = openChannel(peers, "types");
		s.expect(remote && local->isOpen(), "6.4", "the channel is open");
		Received received;
		remote->onMessage([&received](message_variant m) { received.push(std::move(m)); });

		s.when("peer 1 sends an empty string, an empty binary, a string and a binary message");
		local->send(string());
		local->send(binary());
		local->send(string("hello"));
		local->send(binary{byte{1}, byte{2}, byte{3}});

		s.then("peer 2 receives four separate messages with the right type and content");
		waitFor([&] { return received.size() >= 4; }, 5s);
		auto msgs = received.get();
		s.expect(msgs.size() == 4, "6.6", "every message, including empty ones, is delivered");
		s.expect(holds_alternative<string>(msgs[0]) && get<string>(msgs[0]).empty(), "6.6",
		         "an empty string arrives as an empty string (PPID 56)");
		s.expect(holds_alternative<binary>(msgs[1]) && get<binary>(msgs[1]).empty(), "6.6",
		         "an empty binary message arrives as an empty binary message (PPID 57)");
		s.expect(holds_alternative<string>(msgs[2]) && get<string>(msgs[2]) == "hello", "6.6",
		         "a string message keeps its type and content (PPID 51)");
		s.expect(holds_alternative<binary>(msgs[3]) && get<binary>(msgs[3]).size() == 3, "6.6",
		         "a binary message keeps its type and boundaries (PPID 53)");
	});
}

TestResult test_rfc8831_large_message() {
	return run("RFC 8831", "A message larger than the path MTU is fragmented and reassembled", [](Story &s) {
		Peers peers;
		peers.config1.mtu = 1200;
		peers.config2.mtu = 1200;
		peers.create();
		s.given("an open data channel on a path with a 1200 byte MTU");
		auto [local, remote] = openChannel(peers, "large");
		s.expect(remote && local->isOpen(), "6.4", "the channel is open");
		Received received;
		remote->onMessage([&received](message_variant m) { received.push(std::move(m)); });

		size_t size = min<size_t>(local->maxMessageSize(), 200 * 1024);
		s.when("peer 1 sends a " + to_string(size) + " byte binary message");
		binary big(size);
		for (size_t i = 0; i < size; ++i)
			big[i] = byte(i * 7 + 3);
		local->send(big);

		s.then("peer 2 receives it as one message with identical content");
		waitFor([&] { return received.size() >= 1; }, 10s);
		auto msgs = received.get();
		s.expect(msgs.size() == 1 && holds_alternative<binary>(msgs[0]), "6.6",
		         "the large message is delivered as a single message");
		s.expect(get<binary>(msgs[0]) == big, "6.6", "the content is reassembled intact");
	});
}

TestResult test_rfc8831_ordered_delivery() {
	return run("RFC 8831", "Messages on a reliable ordered channel arrive in order", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("an open reliable ordered data channel");
		auto [local, remote] = openChannel(peers, "ordered");
		s.expect(remote && local->isOpen(), "6.4", "the channel is open");
		Received received;
		remote->onMessage([&received](message_variant m) { received.push(std::move(m)); });

		s.when("peer 1 sends 500 numbered messages");
		for (int i = 0; i < 500; ++i)
			local->send(to_string(i));

		s.then("peer 2 receives all of them, in the order they were sent");
		waitFor([&] { return received.size() >= 500; }, 10s);
		auto msgs = received.get();
		s.expect(msgs.size() == 500, "6.1", "a reliable channel loses no message");
		bool ordered = true;
		for (int i = 0; i < int(msgs.size()); ++i)
			if (!holds_alternative<string>(msgs[i]) || get<string>(msgs[i]) != to_string(i))
				ordered = false;
		s.expect(ordered, "6.1", "an ordered channel delivers messages in sequence");
	});
}

TestResult test_rfc8831_close_channel() {
	return run("RFC 8831", "Closing a data channel closes it on the remote side only", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two open data channels between two peers");
		auto [a1, a2] = openChannel(peers, "first");
		auto [b1, b2] = openChannel(peers, "second");
		s.expect(a2 && b2, "6.4", "both channels are open");
		atomic<bool> remoteClosed = false;
		a2->onClosed([&remoteClosed] { remoteClosed = true; });
		Received received;
		b2->onMessage([&received](message_variant m) { received.push(std::move(m)); });

		s.when("peer 1 closes the first channel");
		a1->close();

		s.then("the first channel closes on peer 2, by resetting its SCTP stream");
		s.expect(waitFor([&] { return remoteClosed.load(); }, 5s), "6.7",
		         "closing a channel resets the stream, so the remote end closes too");
		s.and_("the second channel and the peer connection are unaffected");
		s.expect(peers.connected(), "6.7", "the peer connection stays connected");
		b1->send("still here");
		s.expect(waitFor([&] { return received.size() >= 1; }, 5s), "6.7",
		         "other channels keep working");
	});
}

TestResult test_rfc8831_unreliable_lifetime() {
	return run("RFC 8831", "A channel with a packet lifetime is announced as partially reliable", [](Story &s) {
		Peers peers;
		peers.create();
		s.given("two connected peers");
		s.when("peer 1 opens a channel with a 100 ms packet lifetime");
		DataChannelInit init;
		init.reliability.maxPacketLifeTime = 100ms;
		auto [local, remote] = openChannel(peers, "lifetime", init);
		s.then("peer 2 sees the same lifetime limit");
		s.expect(remote != nullptr, "6.4", "the channel is open");
		auto r = remote->reliability();
		s.expect(r.maxPacketLifeTime.has_value() && *r.maxPacketLifeTime == 100ms, "6.4",
		         "the lifetime limit is carried to the remote peer");
		s.expect(!r.maxRetransmits.has_value(), "6.4",
		         "a lifetime-limited channel has no retransmission limit");
	});
}
