/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

// RFC 2818: HTTP Over TLS (secure WebSocket, wss://)

#include "certs.hpp"
#include "story.hpp"

#if RTC_ENABLE_WEBSOCKET

using namespace rtc;
using namespace std;
using namespace story;

namespace {

// A TLS WebSocket server using the localhost certificate (subjectAltName DNS:localhost only)
class TlsServer {
public:
	TlsServer() {
		WebSocketServer::Configuration config;
		config.port = 0;
		config.enableTls = true;
		config.certificatePemFile = writeTempFile("2818-cert.pem", certs::LOCALHOST_CERT);
		config.keyPemFile = writeTempFile("2818-key.pem", certs::LOCALHOST_KEY);
		mServer = make_unique<WebSocketServer>(std::move(config));
		mServer->onClient([this](shared_ptr<WebSocket> ws) {
			lock_guard lock(mMutex);
			mClients.push_back(ws);
			weak_ptr<WebSocket> weak = ws;
			ws->onMessage([weak](message_variant m) {
				if (auto ws = weak.lock())
					ws->send(std::move(m));
			});
		});
	}

	uint16_t port() const { return mServer->port(); }

private:
	unique_ptr<WebSocketServer> mServer;
	mutex mMutex;
	vector<shared_ptr<WebSocket>> mClients;
};

// Connects and returns true if the connection opened and echoed a message
bool connect(const string &url, WebSocket::Configuration config) {
	WebSocket ws(std::move(config));
	atomic<bool> echoed = false;
	ws.onOpen([&ws] { ws.send("ping over tls"); });
	ws.onMessage([&](message_variant m) {
		if (holds_alternative<string>(m) && get<string>(m) == "ping over tls")
			echoed = true;
	});
	ws.open(url);
	bool ok = waitFor([&] { return echoed.load() || ws.readyState() == WebSocket::State::Closed; }, 5s);
	ok = ok && echoed.load();
	ws.close();
	waitFor([&] { return ws.readyState() == WebSocket::State::Closed; }, 2s);
	return ok;
}

WebSocket::Configuration trusting() {
	WebSocket::Configuration config;
	config.caCertificatePemFile = writeTempFile("2818-ca.pem", certs::LOCALHOST_CERT);
	return config;
}

} // namespace

TestResult test_rfc2818_verified_identity() {
	return run("RFC 2818", "A client that trusts the server's certificate connects to its hostname", [](Story &s) {
		TlsServer server;
		s.given("a wss server whose certificate is issued to localhost");
		s.when("a client trusting that certificate connects to wss://localhost");
		bool ok = connect("wss://localhost:" + to_string(server.port()) + "/", trusting());
		s.then("the TLS handshake succeeds and messages flow");
		s.expect(ok, "3.1", "the certificate identity matches the hostname in the URI");
	});
}

TestResult test_rfc2818_hostname_mismatch() {
	return run("RFC 2818", "A certificate without the IP address is refused for an IP URI", [](Story &s) {
		TlsServer server;
		s.given("a wss server whose certificate only names localhost (no IP address)");
		s.when("a client trusting that certificate connects to wss://127.0.0.1");
		bool ok = connect("wss://127.0.0.1:" + to_string(server.port()) + "/", trusting());
		s.then("the client terminates the connection");
		s.expect(!ok, "3.1",
		         "for an IP address, the iPAddress subjectAltName must be present and match");
	});
}

TestResult test_rfc2818_untrusted_certificate() {
	return run("RFC 2818", "A self-signed certificate is refused by default", [](Story &s) {
		TlsServer server;
		s.given("a wss server with a self-signed certificate");
		s.when("a client with the default trust store connects to wss://localhost");
		bool ok = connect("wss://localhost:" + to_string(server.port()) + "/", WebSocket::Configuration{});
		s.then("the client terminates the connection");
		s.expect(!ok, "3.1", "a certificate that cannot be verified terminates the connection");
	});
}

TestResult test_rfc2818_case_insensitive_hostname() {
	return run("RFC 2818", "Hostnames match without regard to case", [](Story &s) {
		TlsServer server;
		s.given("a wss server whose certificate is issued to localhost");
		s.when("a client connects to wss://LocalHost");
		bool ok = connect("wss://LocalHost:" + to_string(server.port()) + "/", trusting());
		s.then("the identity check succeeds");
		s.expect(ok, "3.1", "DNS names are compared case-insensitively");
	});
}

#endif
