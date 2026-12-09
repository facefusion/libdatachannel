/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/certificate.hpp"
#include "impl/tcpserver.hpp"
#include "impl/tcptransport.hpp"
#include "impl/tlstransport.hpp"
#include "impl/verifiedtlstransport.hpp"

#if RTC_ENABLE_WEBSOCKET && !USE_GNUTLS && !USE_MBEDTLS

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

#include <openssl/pem.h>
#include <unistd.h>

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

// A new certificate each time: a certificate holds an init token, keeping one in a static would
// prevent the global cleanup
certificate_ptr serverCertificate() {
	return std::make_shared<Certificate>(
	    Certificate::Generate(CertificateType::Default, "localhost"));
}

string certificatePem(const certificate_ptr &certificate) {
	auto [x509, pkey] = certificate->credentials();
	BIO *bio = BIO_new(BIO_s_mem());
	PEM_write_bio_X509(bio, x509);
	char *data = nullptr;
	long len = BIO_get_mem_data(bio, &data);
	string pem(data, size_t(len));
	BIO_free(bio);
	return pem;
}

// Verified TLS client against a plain TLS server using the self-signed certificate
struct Verified {
	Verified(string host, optional<string> cacert, certificate_ptr certificate) {
		TcpServer server(0, "127.0.0.1");
		clientTcp =
		    std::make_shared<TcpTransport>("127.0.0.1", std::to_string(server.port()), nullptr);
		std::atomic<bool> connected = false;
		clientTcp->onStateChange([&](Transport::State s) {
			if (s == Transport::State::Connected)
				connected = true;
		});
		clientTcp->start();
		serverTcp = server.accept();
		serverTcp->start();
		waitFor([&] { return connected.load(); });
		clientTcp->onStateChange(nullptr);

		serverTls = std::make_shared<TlsTransport>(serverTcp, nullopt, certificate,
		                                           [this](Transport::State s) { serverState = s; });
		clientTls = std::make_shared<VerifiedTlsTransport>(
		    clientTcp, std::move(host), nullptr, [this](Transport::State s) { clientState = s; },
		    std::move(cacert));
	}

	~Verified() {
		clientTls->onStateChange(nullptr);
		serverTls->onStateChange(nullptr);
		clientTls.reset();
		serverTls.reset();
		// Let the poll thread drop the closed sockets before their descriptors get reused
		std::this_thread::sleep_for(5ms);
	}

	bool connect() {
		serverTls->start();
		clientTls->start();
		return waitFor([&] {
			return clientState == Transport::State::Connected ||
			       clientState == Transport::State::Failed;
		});
	}

	shared_ptr<TcpTransport> clientTcp, serverTcp;
	shared_ptr<TlsTransport> serverTls;
	shared_ptr<VerifiedTlsTransport> clientTls;
	std::atomic<Transport::State> clientState = Transport::State::Disconnected;
	std::atomic<Transport::State> serverState = Transport::State::Disconnected;
};

} // namespace

TEST(VerifiedTlsTransport, constructor) {
	// The self-signed server certificate is trusted when given as PEM content
	auto certificate = serverCertificate();
	Verified v("localhost", certificatePem(certificate), certificate);
	CHECK(v.clientTls->isClient());
	CHECK(v.connect());
	CHECK(v.clientState == Transport::State::Connected);
}

TEST(VerifiedTlsTransport, constructor_caFile) {
	char path[] = "/tmp/rtc-unit-ca-XXXXXX";
	int fd = ::mkstemp(path);
	CHECK_GE(fd, 0);
	auto certificate = serverCertificate();
	const string pem = certificatePem(certificate);
	CHECK_EQ(::write(fd, pem.data(), pem.size()), ssize_t(pem.size()));
	::close(fd);
	{
		Verified v("localhost", string(path), certificate);
		CHECK(v.connect());
		CHECK(v.clientState == Transport::State::Connected);
	}
	::unlink(path);
}

TEST(VerifiedTlsTransport, constructor_untrusted) {
	// Without the CA, the self-signed certificate is rejected
	Verified v("localhost", nullopt, serverCertificate());
	CHECK(v.connect());
	CHECK(v.clientState == Transport::State::Failed);
}

TEST(VerifiedTlsTransport, constructor_hostnameMismatch) {
	auto certificate = serverCertificate();
	Verified v("example.com", certificatePem(certificate), certificate);
	CHECK(v.connect());
	CHECK(v.clientState == Transport::State::Failed);
}

TEST(VerifiedTlsTransport, constructor_otherCa) {
	auto other =
	    std::make_shared<Certificate>(Certificate::Generate(CertificateType::Default, "localhost"));
	Verified v("localhost", certificatePem(other), serverCertificate());
	CHECK(v.connect());
	CHECK(v.clientState == Transport::State::Failed);
}

TEST(VerifiedTlsTransport, constructor_missingCaFile) {
	auto tcp = std::make_shared<TcpTransport>("127.0.0.1", "1", nullptr);
	CHECK_THROWS(VerifiedTlsTransport(tcp, "localhost", nullptr, nullptr,
	                                  string("/nonexistent/rtc-unit-ca.pem")));
}

TEST(VerifiedTlsTransport, constructor_invalidPem) {
	auto tcp = std::make_shared<TcpTransport>("127.0.0.1", "1", nullptr);
	CHECK_THROWS(VerifiedTlsTransport(
	    tcp, "localhost", nullptr, nullptr,
	    string("-----BEGIN CERTIFICATE-----\nnot base64 !!!\n-----END CERTIFICATE-----\n")));
}

TEST(VerifiedTlsTransport, destructor) {
	auto certificate = serverCertificate();
	auto v = std::make_unique<Verified>("localhost", certificatePem(certificate), certificate);
	CHECK(v->connect());
	CHECK_NOTHROW(v.reset());
}

#endif
