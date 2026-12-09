/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/certificate.hpp"
#include "impl/dtlstransport.hpp"
#include "impl/icetransport.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

namespace {

template <typename F> bool waitFor(F condition, std::chrono::milliseconds timeout = 5s) {
	const auto end = std::chrono::steady_clock::now() + timeout;
	while (!condition()) {
		if (std::chrono::steady_clock::now() > end)
			return condition();
		std::this_thread::sleep_for(2ms);
	}
	return true;
}

message_ptr bytes(const string &s) {
	auto b = reinterpret_cast<const byte *>(s.data());
	return make_message(b, b + s.size());
}

string str(const message_ptr &m) {
	return string(reinterpret_cast<const char *>(m->data()), m->size());
}

certificate_ptr makeCertificate() {
	return std::make_shared<Certificate>(Certificate::Generate(CertificateType::Default, "test"));
}

// Delivers datagrams asynchronously and in order, like a network
class Wire {
public:
	Wire() : mThread([this] { run(); }) {}
	~Wire() {
		{
			std::lock_guard lock(mMutex);
			mStopping = true;
		}
		mCondition.notify_all();
		mThread.join();
	}

	void post(std::function<void()> task) {
		{
			std::lock_guard lock(mMutex);
			mTasks.push_back(std::move(task));
		}
		mCondition.notify_all();
	}

private:
	void run() {
		std::unique_lock lock(mMutex);
		while (true) {
			mCondition.wait(lock, [&] { return mStopping || !mTasks.empty(); });
			if (mTasks.empty())
				return;
			auto task = std::move(mTasks.front());
			mTasks.pop_front();
			lock.unlock();
			task();
			lock.lock();
		}
	}

	std::mutex mMutex;
	std::condition_variable mCondition;
	std::deque<std::function<void()>> mTasks;
	bool mStopping = false;
	std::thread mThread;
};

// Single delivery thread for the whole process: transports may outlive a test (pending tasks hold
// references) and still send, so the wire is never destroyed
Wire &wire() {
	static Wire *instance = new Wire();
	return *instance;
}

// ICE transport whose datagrams go to a peer through the wire instead of the network
class FakeIce final : public IceTransport {
public:
	FakeIce() : IceTransport(Configuration(), nullptr, nullptr, nullptr) {}

	using Transport::changeState;

	bool send(message_ptr message) override {
		if (!message)
			return false;
		++sent;
		lastDscp = message->dscp;
		if (dropCount > 0) {
			--dropCount;
			return true;
		}
		if (filter && !filter(message))
			return true;
		auto target = peer.lock();
		if (!target)
			return false;
		auto copy = make_message(message->begin(), message->end());
		wire().post([target, copy]() { target->inject(copy); });
		return true;
	}

	void inject(message_ptr message) { recv(std::move(message)); }

	std::weak_ptr<FakeIce> peer;
	std::atomic<int> sent = 0;
	std::atomic<int> dropCount = 0;
	std::atomic<unsigned int> lastDscp = 0;
	std::function<bool(const message_ptr &)> filter; // set before start only

private:
};

// Exposes the protected interface and counts virtual calls
class Exposed final : public DtlsTransport {
public:
	using DtlsTransport::DtlsTransport;
	using DtlsTransport::incoming;
	using DtlsTransport::outgoing;

	~Exposed() { stop(); }

	bool demuxMessage(message_ptr message) override {
		++demuxCount;
		return DtlsTransport::demuxMessage(std::move(message));
	}

	void postHandshake() override {
		++postHandshakeCount;
		DtlsTransport::postHandshake();
	}

	std::atomic<int> demuxCount = 0;
	std::atomic<int> postHandshakeCount = 0;
};

struct Side {
	shared_ptr<FakeIce> ice;
	certificate_ptr certificate;
	shared_ptr<Exposed> dtls;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	std::mutex mutex;
	std::vector<string> received;

	// Shared with the verifier callback, which cannot be unset and may outlive the side
	struct Verifier {
		std::atomic<bool> accept = true;
		std::mutex mutex;
		std::vector<string> fingerprints;
	};
	shared_ptr<Verifier> verifier = std::make_shared<Verifier>();

	std::vector<string> fingerprints() {
		std::lock_guard lock(verifier->mutex);
		return verifier->fingerprints;
	}
	std::atomic<bool> closed = false;

	void create() {
		dtls = std::make_shared<Exposed>(
		    ice, certificate, nullopt, CertificateFingerprint::Algorithm::Sha256,
		    [verifier = verifier](const string &fingerprint) {
			    std::lock_guard lock(verifier->mutex);
			    verifier->fingerprints.push_back(fingerprint);
			    return verifier->accept.load();
		    },
		    [this](Transport::State s) { state = s; });
		dtls->onRecv([this](message_ptr m) {
			std::lock_guard lock(mutex);
			if (m)
				received.push_back(str(m));
			else
				closed = true;
		});
	}

	void detach() {
		if (dtls) {
			dtls->onStateChange(nullptr);
			dtls->onRecv(nullptr);
			dtls.reset();
		}
	}

	std::vector<string> messages() {
		std::lock_guard lock(mutex);
		return received;
	}
};

// DTLS client (active) and server (passive) over a pair of fake ICE transports
struct DtlsPair {
	explicit DtlsPair(bool create = true) {
		client.ice = std::make_shared<FakeIce>();
		server.ice = std::make_shared<FakeIce>();
		client.ice->peer = server.ice;
		server.ice->peer = client.ice;
		// The answerer becomes active, i.e. the DTLS client
		client.ice->setRemoteDescription(server.ice->getLocalDescription(Description::Type::Offer));
		server.ice->setRemoteDescription(client.ice->getLocalDescription(Description::Type::Answer));
		client.ice->changeState(Transport::State::Connected);
		server.ice->changeState(Transport::State::Connected);
		client.certificate = makeCertificate();
		server.certificate = makeCertificate();
		if (create) {
			client.create();
			server.create();
		}
	}

	~DtlsPair() {
		client.detach();
		server.detach();
	}

	bool connect() {
		server.dtls->start();
		client.dtls->start();
		return waitFor([&] {
			return client.state == Transport::State::Connected &&
			       server.state == Transport::State::Connected;
		});
	}

	Side client, server;
};

} // namespace

TEST(DtlsTransport, enqueueRecv) {
	DtlsPair pair;
	CHECK(pair.connect());
	for (int i = 0; i < 50; ++i)
		pair.client.dtls->send(bytes(std::to_string(i)));
	CHECK(waitFor([&] { return pair.server.messages().size() == 50; }));
	auto messages = pair.server.messages();
	CHECK_EQ(messages.front(), string("0"));
	CHECK_EQ(messages.back(), string("49"));
}

TEST(DtlsTransport, Init) {
	CHECK_NOTHROW(DtlsTransport::Init()); // idempotent
	DtlsPair pair;
	CHECK(pair.connect());
}

TEST(DtlsTransport, Cleanup) { CHECK_NOTHROW(DtlsTransport::Cleanup()); }

TEST(DtlsTransport, constructor) {
	DtlsPair pair;
	CHECK(pair.client.dtls->isClient());  // active role
	CHECK(!pair.server.dtls->isClient()); // passive role
	CHECK(pair.client.dtls->state() == Transport::State::Disconnected);
}

TEST(DtlsTransport, constructor_nullCertificate) {
	DtlsPair pair(false);
	CHECK_THROWS_AS(DtlsTransport(pair.client.ice, nullptr, nullopt,
	                              CertificateFingerprint::Algorithm::Sha256, nullptr, nullptr),
	                std::invalid_argument);
}

TEST(DtlsTransport, constructor_actPassIsServer) {
	auto ice = std::make_shared<FakeIce>();
	DtlsTransport dtls(ice, makeCertificate(), 1500, CertificateFingerprint::Algorithm::Sha256,
	                   nullptr, nullptr);
	CHECK(!dtls.isClient());
}

TEST(DtlsTransport, destructor) {
	auto pair = std::make_unique<DtlsPair>();
	pair->server.dtls->start();
	pair->client.dtls->start();
	CHECK_NOTHROW(pair.reset()); // during the handshake
}

TEST(DtlsTransport, start) {
	DtlsPair pair;
	pair.server.dtls->start();
	CHECK(pair.server.state == Transport::State::Connecting);
	pair.client.dtls->start();
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Connected; }));
	CHECK(waitFor([&] { return pair.server.state == Transport::State::Connected; }));
}

TEST(DtlsTransport, start_customMtu) {
	DtlsPair pair(false);
	Side &c = pair.client;
	c.dtls = std::make_shared<Exposed>(c.ice, c.certificate, 600,
	                                   CertificateFingerprint::Algorithm::Sha256,
	                                   [](const string &) { return true; },
	                                   [&](Transport::State s) { c.state = s; });
	pair.server.create();
	// Handshake messages are fragmented to fit the small MTU
	auto largest = std::make_shared<std::atomic<size_t>>(0);
	c.ice->filter = [largest](const message_ptr &m) {
		if (m->size() > *largest)
			*largest = m->size();
		return true;
	};
	CHECK(pair.connect());
	CHECK_LE(largest->load(), size_t(600 - 48));
}

TEST(DtlsTransport, stop) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.client.dtls->stop(); // sends close_notify
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Disconnected; }));
	CHECK(waitFor([&] { return pair.server.closed.load(); }));
	CHECK(pair.server.state == Transport::State::Disconnected);
}

TEST(DtlsTransport, send) {
	DtlsPair pair;
	CHECK(!pair.client.dtls->send(bytes("early"))); // not connected
	CHECK(pair.connect());
	CHECK(!pair.client.dtls->send(nullptr));
	CHECK(pair.client.dtls->send(bytes("hello")));
	CHECK(pair.server.dtls->send(bytes(string(4000, 'b'))));
	CHECK(waitFor([&] { return pair.server.messages().size() == 1; }));
	CHECK(waitFor([&] { return pair.client.messages().size() == 1; }));
	{
		auto m = pair.server.messages();
		CHECK_EQ(m.at(0), string("hello"));
	}
	{
		auto m = pair.client.messages();
		CHECK_EQ(m.at(0), string(4000, 'b'));
	}
}

TEST(DtlsTransport, send_dscp) {
	DtlsPair pair;
	CHECK(pair.connect());
	auto message = bytes("marked");
	message->dscp = 46;
	CHECK(pair.client.dtls->send(message));
	CHECK_EQ(pair.client.ice->lastDscp.load(), 46u); // propagated to the datagram
}

TEST(DtlsTransport, send_lowerFails) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.client.ice->peer.reset(); // the ICE transport drops everything
	CHECK(!pair.client.dtls->send(bytes("lost")));
}

TEST(DtlsTransport, incoming) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.server.dtls->incoming(nullptr); // the lower layer is closed
	CHECK(waitFor([&] { return pair.server.closed.load(); }));
	CHECK(pair.server.state == Transport::State::Disconnected);
}

TEST(DtlsTransport, incoming_nullWhileConnecting) {
	DtlsPair pair;
	pair.server.dtls->start();
	pair.server.dtls->incoming(nullptr);
	CHECK(waitFor([&] { return pair.server.state == Transport::State::Failed; }));
}

TEST(DtlsTransport, incoming_flood) {
	DtlsPair pair;
	CHECK(pair.connect());
	// Garbage records are discarded, the incoming queue is bounded and drops when full
	for (int i = 0; i < 5000; ++i)
		pair.server.dtls->incoming(bytes(string("\x17\xfe\xfd", 3) + string(20, char(i))));
	CHECK(pair.server.state == Transport::State::Connected);
	// Datagrams arriving while the queue is full are dropped: retry until one gets through
	CHECK(waitFor([&] {
		pair.client.dtls->send(bytes("still alive"));
		std::this_thread::sleep_for(10ms);
		auto m = pair.server.messages();
		return !m.empty() && m.back() == "still alive";
	}));
}

TEST(DtlsTransport, incoming_malformedRecords) {
	DtlsPair pair;
	CHECK(pair.connect());
	const string records[] = {
	    string("\x17", 1),                                       // truncated header
	    string("\x17\xfe\xfd\x00\x01\x00\x00\x00\x00\x00\x01\xff\xff", 13), // length past end
	    string("\x16\xfe\xfd\x00\x00\x00\x00\x00\x00\x00\x09\x00\x05", 13), // handshake, short
	    string("\x15\xfe\xfd\x00\x01\x00\x00\x00\x00\x00\x05\x00\x02\x02\x28", 15), // alert
	    string(2000, '\xff'),
	    string(),
	};
	for (const auto &record : records)
		pair.server.dtls->incoming(bytes(record));
	std::this_thread::sleep_for(50ms);
	// Unauthenticated records do not affect the association
	CHECK(pair.server.state == Transport::State::Connected);
	pair.client.dtls->send(bytes("ok"));
	CHECK(waitFor([&] {
		auto m = pair.server.messages();
		return !m.empty() && m.back() == "ok";
	}));
}

TEST(DtlsTransport, outgoing) {
	DtlsPair pair;
	CHECK(pair.connect());
	// The DSCP of the handshake is AF11 (10)
	pair.server.dtls->outgoing(bytes("raw"));
	CHECK_EQ(pair.server.ice->lastDscp.load(), 10u);
}

TEST(DtlsTransport, demuxMessage) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.client.dtls->send(bytes("x"));
	CHECK(waitFor([&] { return pair.server.messages().size() == 1; }));
	CHECK_GT(pair.server.dtls->demuxCount.load(), 0); // every record is offered to the demuxer
}

TEST(DtlsTransport, postHandshake) {
	DtlsPair pair;
	CHECK(pair.connect());
	CHECK_EQ(pair.client.dtls->postHandshakeCount.load(), 1);
	CHECK_EQ(pair.server.dtls->postHandshakeCount.load(), 1);
}

TEST(DtlsTransport, doRecv) {
	DtlsPair pair;
	pair.server.dtls->start();
	// Garbage before the ClientHello is ignored by the server
	pair.server.dtls->incoming(bytes("not dtls at all"));
	pair.client.dtls->start();
	CHECK(waitFor([&] {
		return pair.client.state == Transport::State::Connected &&
		       pair.server.state == Transport::State::Connected;
	}));
}

TEST(DtlsTransport, doRecv_afterStop) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.server.dtls->stop();
	CHECK(waitFor([&] { return pair.server.state == Transport::State::Disconnected; }));
	pair.server.dtls->incoming(bytes("late")); // dropped, the queue is stopped
	std::this_thread::sleep_for(20ms);
	CHECK(pair.server.messages().empty());
}

TEST(DtlsTransport, CertificateCallback) {
	DtlsPair pair;
	CHECK(pair.connect());
	// Each side verifies the fingerprint of the peer certificate (OpenSSL may call the callback
	// several times for the same self-signed certificate)
	for (auto [side, peer] : {std::make_pair(&pair.client, &pair.server),
	                          std::make_pair(&pair.server, &pair.client)}) {
		auto fingerprints = side->fingerprints();
		CHECK(!fingerprints.empty());
		for (const auto &fingerprint : fingerprints)
			CHECK_EQ(fingerprint, peer->certificate->fingerprint().value);
	}
}

TEST(DtlsTransport, CertificateCallback_rejected) {
	DtlsPair pair;
	pair.client.verifier->accept = false; // the client rejects the server certificate
	pair.server.dtls->start();
	pair.client.dtls->start();
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Failed; }));
	CHECK(waitFor([&] { return pair.server.state == Transport::State::Failed; }));
}

TEST(DtlsTransport, WriteCallback) {
	DtlsPair pair;
	CHECK(pair.connect());
	CHECK_GT(pair.client.ice->sent.load(), 0); // handshake flights are written to ICE
}

TEST(DtlsTransport, ReadCallback) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.server.dtls->send(bytes("read"));
	CHECK(waitFor([&] { return pair.client.messages().size() == 1; }));
}

TEST(DtlsTransport, TimeoutCallback) {
	// The first flight of the client is lost: it is retransmitted after the timeout (1s)
	DtlsPair pair;
	pair.client.ice->dropCount = 1;
	CHECK(pair.connect());
}

TEST(DtlsTransport, ExportKeysCallback) {
	// Keying material is only exported with Mbed TLS; the handshake completes with OpenSSL
	DtlsPair pair;
	CHECK(pair.connect());
	CHECK_EQ(pair.client.dtls->postHandshakeCount.load(), 1);
}

TEST(DtlsTransport, SetTimerCallback) {
	// Lost server flight: retransmitted by the server timer
	DtlsPair pair;
	pair.server.ice->dropCount = 1;
	CHECK(pair.connect());
}

TEST(DtlsTransport, GetTimerCallback) {
	DtlsPair pair;
	pair.server.dtls->start();
	pair.client.dtls->start();
	std::this_thread::sleep_for(10ms); // timers are armed while connecting
	CHECK(waitFor([&] { return pair.client.state == Transport::State::Connected; }));
}

TEST(DtlsTransport, handleTimeout) {
	// No answer at all: the client keeps retransmitting its ClientHello
	auto ice = std::make_shared<FakeIce>();
	auto other = std::make_shared<FakeIce>();
	ice->setRemoteDescription(other->getLocalDescription(Description::Type::Offer));
	ice->changeState(Transport::State::Connected);
	auto dtls = std::make_shared<DtlsTransport>(ice, makeCertificate(), nullopt,
	                                            CertificateFingerprint::Algorithm::Sha256,
	                                            [](const string &) { return true; }, nullptr);
	dtls->start();
	CHECK(waitFor([&] { return ice->sent >= 2; }, 3s));
	CHECK(dtls->state() == Transport::State::Connecting);
	dtls->stop();
}

TEST(DtlsTransport, InfoCallback) {
	DtlsPair pair;
	CHECK(pair.connect());
	pair.server.dtls->stop(); // close_notify alert: the peer closes cleanly
	CHECK(waitFor([&] { return pair.client.closed.load(); }));
	CHECK(pair.client.state == Transport::State::Disconnected);
}

TEST(DtlsTransport, BioMethodNew) {
	// The custom BIO is created for each transport
	DtlsPair pair;
	CHECK(pair.client.dtls != nullptr && pair.server.dtls != nullptr);
}

TEST(DtlsTransport, BioMethodFree) {
	auto pair = std::make_unique<DtlsPair>();
	CHECK(pair->connect());
	CHECK_NOTHROW(pair.reset());
}

TEST(DtlsTransport, BioMethodWrite) {
	DtlsPair pair;
	pair.client.dtls->start(); // ClientHello written through the BIO
	CHECK(waitFor([&] { return pair.client.ice->sent >= 1; }));
}

TEST(DtlsTransport, BioMethodCtrl) {
	// Flush and MTU queries are answered by the BIO, MTU discovery is disabled
	DtlsPair pair;
	CHECK(pair.connect());
	CHECK(pair.client.dtls->send(bytes(string(3000, 'm'))));
	CHECK(waitFor([&] { return pair.server.messages().size() == 1; }));
}
