/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/icetransport.hpp"

#include "rtc/global.hpp"

#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <vector>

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

// Copy of a description with another DTLS setup role
Description withRole(const Description &description, Description::Role role) {
	static const char *names[] = {"actpass", "passive", "active"};
	string sdp = description.generateApplicationSdp();
	for (const char *name : names) {
		const string attribute = string("a=setup:") + name;
		if (size_t pos = sdp.find(attribute); pos != string::npos) {
			sdp.replace(pos, attribute.size(), string("a=setup:") + names[int(role)]);
			break;
		}
	}
	return Description(sdp, description.type());
}

Configuration loopbackConfig() {
	Configuration config;
	config.bindAddress = "127.0.0.1";
	return config;
}

// Captures library logs at the given level for the lifetime of the object
struct LogCapture {
	explicit LogCapture(LogLevel level) {
		InitLogger(level, [this](LogLevel, string message) {
			std::lock_guard lock(mutex);
			messages.push_back(std::move(message));
		});
	}
	~LogCapture() { InitLogger(LogLevel::None, nullptr); }

	bool contains(const string &needle) {
		std::lock_guard lock(mutex);
		for (const auto &m : messages)
			if (m.find(needle) != string::npos)
				return true;
		return false;
	}

	std::mutex mutex;
	std::vector<string> messages;
};

struct Agent {
	explicit Agent(const Configuration &config = loopbackConfig()) {
		ice = std::make_shared<IceTransport>(
		    config,
		    [this](const Candidate &candidate) {
			    std::lock_guard lock(mutex);
			    candidates.push_back(candidate);
		    },
		    [this](Transport::State s) {
			    state = s;
			    std::lock_guard lock(mutex);
			    states.push_back(s);
		    },
		    [this](IceTransport::GatheringState s) {
			    gathering = s;
			    std::lock_guard lock(mutex);
			    gatheringStates.push_back(s);
		    });
		ice->onRecv([this](message_ptr m) {
			std::lock_guard lock(mutex);
			if (m)
				received.push_back(str(m));
		});
	}

	~Agent() {
		ice->onRecv(nullptr);
		ice->onStateChange(nullptr);
	}

	std::vector<Candidate> takeCandidates() {
		std::lock_guard lock(mutex);
		return std::exchange(candidates, {});
	}

	bool connected() const {
		return state == Transport::State::Connected || state == Transport::State::Completed;
	}

	shared_ptr<IceTransport> ice;
	std::mutex mutex;
	std::vector<Candidate> candidates;
	std::vector<Transport::State> states;
	std::vector<IceTransport::GatheringState> gatheringStates;
	std::vector<string> received;
	std::atomic<Transport::State> state = Transport::State::Disconnected;
	std::atomic<IceTransport::GatheringState> gathering = IceTransport::GatheringState::New;
};

// Two agents connected on loopback, candidates are trickled from the test thread
struct AgentPair {
	AgentPair() = default;
	explicit AgentPair(const Configuration &config) : a(config), b(config) {}

	void negotiate() {
		b.ice->setRemoteDescription(a.ice->getLocalDescription(Description::Type::Offer));
		a.ice->setRemoteDescription(b.ice->getLocalDescription(Description::Type::Answer));
	}

	bool connect() {
		negotiate();
		a.ice->gatherLocalCandidates("0");
		b.ice->gatherLocalCandidates("0");
		return waitFor([&] {
			for (auto &c : a.takeCandidates())
				if (c.resolve(Candidate::ResolveMode::Simple))
					b.ice->addRemoteCandidate(c);
			for (auto &c : b.takeCandidates())
				if (c.resolve(Candidate::ResolveMode::Simple))
					a.ice->addRemoteCandidate(c);
			return a.connected() && b.connected();
		});
	}

	Agent a, b;
};

} // namespace

TEST(IceTransport, Init) {
	CHECK_NOTHROW(IceTransport::Init()); // no-op with libjuice
	Agent agent;
	CHECK(agent.ice != nullptr);
}

TEST(IceTransport, Cleanup) { CHECK_NOTHROW(IceTransport::Cleanup()); }

TEST(IceTransport, constructor) {
	Agent agent;
	CHECK(agent.ice->state() == Transport::State::Disconnected);
	CHECK(agent.gathering == IceTransport::GatheringState::New);
	// Note: IceTransport::gatheringState() is declared but never defined (link error if used)
	CHECK(agent.ice->role() == Description::Role::ActPass);
}

TEST(IceTransport, constructor_options) {
	Configuration config = loopbackConfig();
	config.enableIceUdpMux = true;
	config.enableIceTcp = true;
	config.portRangeBegin = 40000;
	config.portRangeEnd = 40100;
	// Local servers only: STUN without port gets the default one, TURN over TCP/TLS is skipped
	config.iceServers.emplace_back("stun:127.0.0.1");
	config.iceServers.emplace_back(IceServer("127.0.0.1", 3479, "user", "pass",
	                                         IceServer::RelayType::TurnTcp));
	config.iceServers.emplace_back(IceServer("", 3478)); // empty hostname is ignored
	Agent agent(config);
	CHECK(agent.ice != nullptr);
}

TEST(IceTransport, constructor_logLevels) {
	// Maps every library log level to a libjuice log level
	for (auto level : {LogLevel::Fatal, LogLevel::Error, LogLevel::Warning, LogLevel::Info,
	                   LogLevel::Debug, LogLevel::Verbose}) {
		LogCapture capture(level);
		Agent agent;
		CHECK(agent.ice != nullptr);
	}
}

TEST(IceTransport, setIceAttributes) {
	Agent agent;
	agent.ice->setIceAttributes("ufrag1234", "passwordpasswordpassword");
	auto description = agent.ice->getLocalDescription(Description::Type::Offer);
	CHECK_EQ(description.iceUfrag(), optional<string>("ufrag1234"));
	CHECK_EQ(description.icePwd(), optional<string>("passwordpasswordpassword"));
}

TEST(IceTransport, setIceAttributes_invalid) {
	Agent agent;
	CHECK_THROWS_AS(agent.ice->setIceAttributes("abc", "passwordpasswordpassword"),
	                std::invalid_argument); // ufrag too short
	CHECK_THROWS_AS(agent.ice->setIceAttributes("ufrag1234", "short"), std::invalid_argument);
	CHECK_THROWS_AS(agent.ice->setIceAttributes("bad ufrag", "passwordpasswordpassword"),
	                std::invalid_argument);
}

TEST(IceTransport, setIceAttributes_afterGathering) {
	Agent agent;
	agent.ice->gatherLocalCandidates("0");
	CHECK_THROWS_AS(agent.ice->setIceAttributes("ufrag1234", "passwordpasswordpassword"),
	                std::invalid_argument);
}

TEST(IceTransport, addIceServer) {
	// TURN servers: UDP ones are added (at most two), the others are skipped with a warning
	Configuration config = loopbackConfig();
	config.iceServers.emplace_back(IceServer("127.0.0.1", 0, "u", "p", IceServer::RelayType::TurnUdp));
	config.iceServers.emplace_back(IceServer("127.0.0.1", 3480, "u", "p", IceServer::RelayType::TurnUdp));
	config.iceServers.emplace_back(IceServer("127.0.0.1", 3481, "u", "p", IceServer::RelayType::TurnUdp));
	config.iceServers.emplace_back(IceServer("127.0.0.1", 3482, "u", "p", IceServer::RelayType::TurnTls));
	Agent agent(config);
	CHECK(agent.ice != nullptr);
}

TEST(IceTransport, addIceServer_additional) {
	Agent agent;
	std::vector<IceServer> servers;
	servers.emplace_back("stun:127.0.0.1:3478"); // only TURN is supported here: skipped
	servers.emplace_back(IceServer("", 3478));     // empty: skipped
	servers.emplace_back(IceServer("127.0.0.1", 3478, "u", "p", IceServer::RelayType::TurnUdp));
	CHECK_NOTHROW(agent.ice->gatherLocalCandidates("0", servers));
}

TEST(IceTransport, destructor) {
	auto agent = std::make_unique<Agent>();
	agent->ice->gatherLocalCandidates("0");
	CHECK_NOTHROW(agent.reset()); // while gathering
}

TEST(IceTransport, role) {
	AgentPair pair;
	CHECK(pair.a.ice->role() == Description::Role::ActPass);
	pair.negotiate();
	CHECK(pair.b.ice->role() == Description::Role::Active);  // answerer picks active
	CHECK(pair.a.ice->role() == Description::Role::Passive); // offerer follows
}

TEST(IceTransport, getLocalDescription) {
	Agent agent;
	auto offer = agent.ice->getLocalDescription(Description::Type::Offer);
	CHECK(offer.type() == Description::Type::Offer);
	CHECK(offer.role() == Description::Role::ActPass);
	CHECK(offer.iceUfrag().has_value());
	CHECK(offer.icePwd().has_value());
	auto options = offer.iceOptions();
	CHECK(std::find(options.begin(), options.end(), "trickle") != options.end());

	auto answer = agent.ice->getLocalDescription(Description::Type::Answer);
	CHECK(answer.type() == Description::Type::Answer);
	CHECK(answer.iceUfrag() == offer.iceUfrag()); // same agent credentials
}

TEST(IceTransport, setRemoteDescription) {
	Agent a, b;
	b.ice->setRemoteDescription(a.ice->getLocalDescription(Description::Type::Offer));
	CHECK(b.ice->role() == Description::Role::Active);
}

TEST(IceTransport, setRemoteDescription_activeRemote) {
	Agent a, b;
	// Not legal in an offer, but the role is followed
	Description offer =
	    withRole(a.ice->getLocalDescription(Description::Type::Offer), Description::Role::Active);
	CHECK(offer.role() == Description::Role::Active);
	b.ice->setRemoteDescription(offer);
	CHECK(b.ice->role() == Description::Role::Passive);
}

TEST(IceTransport, setRemoteDescription_actpassAnswer) {
	Agent a, b;
	Description answer =
	    withRole(b.ice->getLocalDescription(Description::Type::Answer), Description::Role::ActPass);
	CHECK(answer.role() == Description::Role::ActPass);
	CHECK_THROWS_AS(a.ice->setRemoteDescription(answer), std::invalid_argument);
}

TEST(IceTransport, setRemoteDescription_incompatibleRoles) {
	AgentPair pair;
	pair.negotiate(); // a is passive
	Description answer = withRole(pair.b.ice->getLocalDescription(Description::Type::Answer),
	                              Description::Role::Passive);
	CHECK(answer.role() == Description::Role::Passive);
	CHECK_THROWS_AS(pair.a.ice->setRemoteDescription(answer), std::invalid_argument);
}

TEST(IceTransport, setRemoteDescription_missingCredentials) {
	Agent agent;
	Description remote("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
	                   "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:0\r\n",
	                   Description::Type::Offer);
	CHECK_THROWS_AS(agent.ice->setRemoteDescription(remote), std::invalid_argument);
}

TEST(IceTransport, addRemoteCandidate) {
	AgentPair pair;
	pair.negotiate();
	Candidate candidate("candidate:1 1 UDP 2122317823 127.0.0.1 50000 typ host", "0");
	CHECK(candidate.resolve(Candidate::ResolveMode::Simple));
	CHECK(pair.a.ice->addRemoteCandidate(candidate));
}

TEST(IceTransport, addRemoteCandidate_unresolved) {
	AgentPair pair;
	pair.negotiate();
	Candidate candidate("candidate:1 1 UDP 2122317823 host.invalid 50000 typ host", "0");
	CHECK(!pair.a.ice->addRemoteCandidate(candidate)); // never resolved
}

TEST(IceTransport, gatherLocalCandidates) {
	Agent agent;
	agent.ice->gatherLocalCandidates("data");
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
	auto candidates = agent.takeCandidates();
	CHECK(!candidates.empty());
	for (const auto &c : candidates) {
		CHECK_EQ(c.mid(), string("data"));
		CHECK(c.type() == Candidate::Type::Host);
	}
	std::lock_guard lock(agent.mutex);
	CHECK_EQ(agent.gatheringStates.size(), size_t(2));
	CHECK(agent.gatheringStates[0] == IceTransport::GatheringState::InProgress);
}

TEST(IceTransport, getLocalAddress) {
	AgentPair pair;
	CHECK(!pair.a.ice->getLocalAddress().has_value());
	CHECK(pair.connect());
	auto address = pair.a.ice->getLocalAddress();
	CHECK(address.has_value());
	CHECK_EQ(address->rfind("127.0.0.1:", 0), size_t(0));
}

TEST(IceTransport, getRemoteAddress) {
	AgentPair pair;
	CHECK(!pair.a.ice->getRemoteAddress().has_value());
	CHECK(pair.connect());
	CHECK_EQ(pair.a.ice->getRemoteAddress(), pair.b.ice->getLocalAddress());
}

TEST(IceTransport, getSelectedCandidatePair) {
	AgentPair pair;
	Candidate local, remote;
	CHECK(!pair.a.ice->getSelectedCandidatePair(&local, &remote));
	CHECK(pair.connect());
	CHECK(pair.a.ice->getSelectedCandidatePair(&local, &remote));
	CHECK(local.isResolved());
	CHECK(remote.isResolved());
	CHECK_EQ(local.address(), optional<string>("127.0.0.1"));
	CHECK_EQ(local.mid(), string("0"));
	CHECK(pair.b.ice->getSelectedCandidatePair(nullptr, nullptr));
}

TEST(IceTransport, send) {
	AgentPair pair;
	CHECK(!pair.a.ice->send(bytes("early"))); // not connected
	CHECK(pair.connect());
	CHECK(!pair.a.ice->send(nullptr));
	CHECK(pair.a.ice->send(bytes("datagram")));
	CHECK(waitFor([&] {
		std::lock_guard lock(pair.b.mutex);
		return !pair.b.received.empty();
	}));
	std::lock_guard lock(pair.b.mutex);
	CHECK_EQ(pair.b.received[0], string("datagram"));
}

TEST(IceTransport, outgoing) {
	AgentPair pair;
	CHECK(pair.connect());
	auto message = bytes("marked");
	message->dscp = 46; // EF
	CHECK(pair.b.ice->send(message));
	CHECK(waitFor([&] {
		std::lock_guard lock(pair.a.mutex);
		return !pair.a.received.empty();
	}));
}

TEST(IceTransport, changeGatheringState) {
	Agent agent;
	agent.ice->gatherLocalCandidates("0");
	CHECK(agent.gathering != IceTransport::GatheringState::New); // InProgress set synchronously
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
	std::lock_guard lock(agent.mutex);
	CHECK_EQ(agent.gatheringStates.size(), size_t(2)); // each state is reported once
}

TEST(IceTransport, processStateChange) {
	AgentPair pair;
	CHECK(pair.connect());
	CHECK(waitFor([&] { return pair.a.state == Transport::State::Completed || pair.a.connected(); }));
	std::lock_guard lock(pair.a.mutex);
	CHECK(!pair.a.states.empty());
	CHECK(pair.a.states.front() == Transport::State::Connecting);
}

TEST(IceTransport, processCandidate) {
	Agent agent;
	agent.ice->gatherLocalCandidates("7");
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
	auto candidates = agent.takeCandidates();
	CHECK(!candidates.empty());
	CHECK_EQ(candidates[0].mid(), string("7"));
	CHECK(candidates[0].resolve(Candidate::ResolveMode::Simple));
	CHECK_EQ(candidates[0].address(), optional<string>("127.0.0.1"));
	CHECK(candidates[0].port().has_value());
}

TEST(IceTransport, processGatheringDone) {
	Agent agent;
	agent.ice->gatherLocalCandidates("0");
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
}

TEST(IceTransport, StateChangeCallback) {
	AgentPair pair;
	CHECK(pair.connect());
	CHECK(pair.b.connected());
}

TEST(IceTransport, CandidateCallback) {
	// An exception thrown by the candidate callback is caught
	std::atomic<int> calls = 0;
	std::atomic<bool> complete = false;
	auto ice = std::make_shared<IceTransport>(
	    loopbackConfig(),
	    [&](const Candidate &) {
		    ++calls;
		    throw std::runtime_error("callback failure");
	    },
	    nullptr,
	    [&](IceTransport::GatheringState s) {
		    if (s == IceTransport::GatheringState::Complete)
			    complete = true;
	    });
	ice->gatherLocalCandidates("0");
	CHECK(waitFor([&] { return complete.load(); }));
	CHECK_GT(calls.load(), 0);
}

TEST(IceTransport, GatheringDoneCallback) {
	// An exception thrown by the gathering state callback is caught on the agent thread
	std::atomic<int> calls = 0;
	auto ice = std::make_shared<IceTransport>(
	    loopbackConfig(), [](const Candidate &) {}, nullptr, [&](IceTransport::GatheringState s) {
		    ++calls;
		    if (s == IceTransport::GatheringState::Complete)
			    throw std::runtime_error("callback failure");
	    });
	ice->gatherLocalCandidates("0");
	CHECK(waitFor([&] { return calls == 2; }));
}

TEST(IceTransport, RecvCallback) {
	AgentPair pair;
	CHECK(pair.connect());
	for (int i = 0; i < 5; ++i)
		pair.a.ice->send(bytes(std::to_string(i)));
	CHECK(waitFor([&] {
		std::lock_guard lock(pair.b.mutex);
		return pair.b.received.size() == 5;
	}));
}

TEST(IceTransport, LogCallback) {
	LogCapture capture(LogLevel::Info);
	Agent agent;
	agent.ice->gatherLocalCandidates("0");
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
	CHECK(capture.contains("juice: "));
}

// The following functions only exist with libnice (USE_NICE), the tests check the equivalent
// behavior with libjuice
TEST(MainLoopWrapper, constructor) {
	// libjuice agents run their own threads: several agents can coexist
	Agent a, b, c;
	CHECK(a.ice && b.ice && c.ice);
}

TEST(MainLoopWrapper, destructor) {
	for (int i = 0; i < 3; ++i) {
		Agent agent;
		agent.ice->gatherLocalCandidates("0");
	}
}

TEST(MainLoopWrapper, get) {
	Agent agent;
	CHECK_NOTHROW(agent.ice->gatherLocalCandidates("0"));
}

TEST(IceTransport, processTimeout) {
	// No trickle timeout with libjuice: gathering completes by itself
	Agent agent;
	agent.ice->gatherLocalCandidates("0");
	CHECK(waitFor([&] { return agent.gathering == IceTransport::GatheringState::Complete; }));
}

TEST(IceTransport, AddressToString) {
	AgentPair pair;
	CHECK(pair.connect());
	auto address = pair.b.ice->getLocalAddress();
	CHECK(address.has_value());
	CHECK_NE(address->find(':'), string::npos); // address:port
}

TEST(IceTransport, TimeoutCallback) {
	AgentPair pair;
	CHECK(pair.connect());
	CHECK(pair.a.gathering != IceTransport::GatheringState::New);
}
