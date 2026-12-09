/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "rtc/websocket.hpp"

#include "impl/certificate.hpp"
#include "impl/websocketserver.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#if !USE_GNUTLS && !USE_MBEDTLS
#include <openssl/pem.h>
#include <unistd.h>
#endif

#if RTC_ENABLE_WEBSOCKET

using namespace rtc;
using namespace std::chrono_literals;

using ImplServer = impl::WebSocketServer;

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

ImplServer::Configuration loopback() {
	ImplServer::Configuration config;
	config.port = 0;
	config.bindAddress = "127.0.0.1";
	return config;
}

#if !USE_GNUTLS && !USE_MBEDTLS
// Generate a self-signed certificate and return it as PEM strings
std::pair<string, string> generatePem() {
	auto certificate = impl::Certificate::Generate(CertificateType::Default, "localhost");
	auto [x509, pkey] = certificate.credentials();
	auto toString = [](auto write) {
		BIO *bio = BIO_new(BIO_s_mem());
		write(bio);
		char *data = nullptr;
		long len = BIO_get_mem_data(bio, &data);
		string result(data, size_t(len));
		BIO_free(bio);
		return result;
	};
	string crt = toString([x509 = x509](BIO *bio) { PEM_write_bio_X509(bio, x509); });
	string key = toString([pkey = pkey](BIO *bio) {
		PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
	});
	return {crt, key};
}

string writeTemp(const string &content) {
	char path[] = "/tmp/rtc-unit-XXXXXX";
	int fd = ::mkstemp(path);
	::close(fd);
	std::ofstream(path) << content;
	return path;
}
#endif

} // namespace

TEST(WebSocketServer, constructor) {
	ImplServer server(loopback());
	CHECK(server.tcpServer);
	CHECK_NE(server.tcpServer->port(), uint16_t(0));
	CHECK(!server.clientCallback);
}

TEST(WebSocketServer, constructor_tlsGenerated) {
	auto config = loopback();
	config.enableTls = true;
	CHECK_NOTHROW(ImplServer(config));
}

#if !USE_GNUTLS && !USE_MBEDTLS
TEST(WebSocketServer, constructor_tlsFromPem) {
	auto [certificatePem, keyPem] = generatePem();
	auto config = loopback();
	config.enableTls = true;
	config.certificatePemFile = certificatePem; // PEM content instead of a file name
	config.keyPemFile = keyPem;
	ImplServer server(config);
	shared_ptr<WebSocket> incoming;
	server.clientCallback = [&incoming](shared_ptr<WebSocket> ws) {
		std::atomic_store(&incoming, ws);
	};

	WebSocket::Configuration clientConfig;
	clientConfig.disableTlsVerification = true;
	std::atomic<bool> open = false;
	WebSocket ws(clientConfig);
	ws.onOpen([&]() { open = true; });
	ws.open("wss://127.0.0.1:" + std::to_string(server.tcpServer->port()) + "/");
	CHECK(waitFor([&]() { return open.load(); }));
}

TEST(WebSocketServer, constructor_tlsFromFiles) {
	auto [certificatePem, keyPem] = generatePem();
	const string certificateFile = writeTemp(certificatePem);
	const string keyFile = writeTemp(keyPem);
	auto config = loopback();
	config.enableTls = true;
	config.certificatePemFile = certificateFile;
	config.keyPemFile = keyFile;
	CHECK_NOTHROW(ImplServer(config));

	// The client accepts the same certificate files and content
	WebSocket::Configuration clientFiles;
	clientFiles.certificatePemFile = certificateFile;
	clientFiles.keyPemFile = keyFile;
	CHECK_NOTHROW(WebSocket{clientFiles});
	WebSocket::Configuration clientPem;
	clientPem.certificatePemFile = certificatePem;
	clientPem.keyPemFile = keyPem;
	CHECK_NOTHROW(WebSocket{clientPem});

	std::remove(certificateFile.c_str());
	std::remove(keyFile.c_str());
}
#endif

TEST(WebSocketServer, constructor_tlsErrors) {
	auto config = loopback();
	config.enableTls = true;
	config.keyPemFile = "key.pem"; // certificate missing
	CHECK_THROWS_AS(ImplServer(config), std::invalid_argument);
	config.certificatePemFile = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n";
	config.keyPemFile = "-----BEGIN PRIVATE KEY-----\nAAAA\n-----END PRIVATE KEY-----\n";
	CHECK_THROWS(ImplServer(config));
}

TEST(WebSocketServer, destructor) {
	auto server = std::make_unique<ImplServer>(loopback());
	server.reset(); // joins the thread
	CHECK(!server);
}

TEST(WebSocketServer, stop) {
	ImplServer server(loopback());
	server.stop();
	server.stop();
	CHECK(server.tcpServer);
}

TEST(WebSocketServer, runLoop) {
	ImplServer server(loopback());
	std::atomic<int> clients = 0;
	shared_ptr<WebSocket> incoming;
	server.clientCallback = [&](shared_ptr<WebSocket> ws) {
		incoming = ws;
		++clients;
	};
	WebSocket ws;
	ws.open("ws://127.0.0.1:" + std::to_string(server.tcpServer->port()) + "/");
	CHECK(waitFor([&]() { return ws.isOpen() && clients == 1; }));
	CHECK(incoming->isOpen());
	server.stop();
	incoming->resetCallbacks();
}

TEST(WebSocketServer, runLoop_noCallbackDropsConnection) {
	ImplServer server(loopback());
	std::atomic<int> closed = 0;
	WebSocket ws;
	ws.onClosed([&]() { ++closed; });
	ws.open("ws://127.0.0.1:" + std::to_string(server.tcpServer->port()) + "/");
	CHECK(waitFor([&]() { return closed == 1; }));
	CHECK(!ws.isOpen());
}

#endif
