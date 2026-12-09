/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/certificate.hpp"
#include "impl/tls.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <memory>

#include <unistd.h>

using namespace rtc;
using namespace rtc::impl;

#if USE_GNUTLS

TEST(tls, check) {
	CHECK(gnutls::check(GNUTLS_E_SUCCESS));
	CHECK(!gnutls::check(GNUTLS_E_AGAIN)); // non-fatal
	CHECK_THROWS_AS(gnutls::check(GNUTLS_E_MEMORY_ERROR, "test"), std::runtime_error);
}

TEST(tls, new_credentials) {
	auto creds = gnutls::new_credentials();
	CHECK(creds != nullptr);
	gnutls::free_credentials(creds);
}

TEST(tls, free_credentials) { gnutls::free_credentials(gnutls::new_credentials()); }

TEST(tls, new_crt) {
	auto crt = gnutls::new_crt();
	CHECK(crt != nullptr);
	gnutls::free_crt(crt);
}

TEST(tls, free_crt) { gnutls::free_crt(gnutls::new_crt()); }

TEST(tls, new_privkey) {
	auto privkey = gnutls::new_privkey();
	CHECK(privkey != nullptr);
	gnutls::free_privkey(privkey);
}

TEST(tls, free_privkey) { gnutls::free_privkey(gnutls::new_privkey()); }

TEST(tls, make_datum) {
	char data[] = "abc";
	auto datum = gnutls::make_datum(data, 3);
	CHECK(datum.data == reinterpret_cast<unsigned char *>(data));
	CHECK_EQ(datum.size, 3u);
}

#elif USE_MBEDTLS

TEST(tls, init) { mbedtls::init(); }

TEST(tls, safe_psa) {
	CHECK_EQ(mbedtls::safe_psa([]() { return 42; }), 42);
}

TEST(tls, random_func) {
	mbedtls::init();
	unsigned char a[32] = {}, b[32] = {};
	CHECK_EQ(mbedtls::random_func(nullptr, a, sizeof(a)), 0);
	CHECK_EQ(mbedtls::random_func(nullptr, b, sizeof(b)), 0);
	CHECK(std::memcmp(a, b, sizeof(a)) != 0);
}

TEST(tls, check) {
	CHECK(mbedtls::check(0));
	CHECK(!mbedtls::check(MBEDTLS_ERR_SSL_WANT_READ));
	CHECK_THROWS_AS(mbedtls::check(MBEDTLS_ERR_SSL_ALLOC_FAILED, "test"), std::runtime_error);
}

TEST(tls, format_time) {
	CHECK_EQ(mbedtls::format_time(std::chrono::system_clock::from_time_t(0)),
	         string("19700101000000"));
}

TEST(tls, new_pk_context) { CHECK(mbedtls::new_pk_context() != nullptr); }

TEST(tls, new_x509_crt) { CHECK(mbedtls::new_x509_crt() != nullptr); }

#else // OPENSSL

#include <openssl/x509.h>

namespace {

string writeTempFile(const string &content) {
	char name[] = "/tmp/rtc-unit-tls-XXXXXX";
	int fd = ::mkstemp(name);
	if (fd < 0)
		throw std::runtime_error("mkstemp failed");
	::close(fd);
	std::ofstream(name, std::ios::binary) << content;
	return name;
}

string readBio(BIO *bio) {
	char *data = nullptr;
	long size = BIO_get_mem_data(bio, &data);
	return string(data, size_t(size));
}

string certificatePem(const string &commonName) {
	auto certificate = Certificate::Generate(CertificateType::Ecdsa, commonName);
	BIO *bio = BIO_new(BIO_s_mem());
	PEM_write_bio_X509(bio, std::get<0>(certificate.credentials()));
	string pem = readBio(bio);
	BIO_free(bio);
	return pem;
}

// Empty CRL signed by a fresh certificate, in PEM
string crlPem() {
	auto certificate = Certificate::Generate(CertificateType::Ecdsa, "unit-crl");
	auto [x509, pkey] = certificate.credentials();
	X509_CRL *crl = X509_CRL_new();
	X509_CRL_set_version(crl, 1);
	X509_CRL_set_issuer_name(crl, X509_get_subject_name(x509));
	ASN1_TIME *now = ASN1_TIME_set(nullptr, std::time(nullptr));
	X509_CRL_set1_lastUpdate(crl, now);
	ASN1_TIME_free(now);
	X509_CRL_sign(crl, pkey, EVP_sha256());
	BIO *bio = BIO_new(BIO_s_mem());
	PEM_write_bio_X509_CRL(bio, crl);
	string pem = readBio(bio);
	BIO_free(bio);
	X509_CRL_free(crl);
	return pem;
}

using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;

SslCtxPtr newContext() { return SslCtxPtr(SSL_CTX_new(TLS_method()), SSL_CTX_free); }

int storeSize(SSL_CTX *ctx) {
	return sk_X509_OBJECT_num(X509_STORE_get0_objects(SSL_CTX_get_cert_store(ctx)));
}

} // namespace

TEST(tls, init) {
	openssl::init();
	openssl::init(); // idempotent
	CHECK(ERR_reason_error_string(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_BAD_LENGTH)) != nullptr);
}

TEST(tls, error_string) {
	openssl::init();
	const string message = openssl::error_string(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_BAD_LENGTH));
	CHECK(message.find("bad length") != string::npos);
	CHECK(!openssl::error_string(0).empty());
	CHECK_LT(openssl::error_string(~0ul).size(), size_t(256)); // bounded buffer
}

TEST(tls, check) {
	CHECK(openssl::check(1));
	CHECK(openssl::check(42));
	CHECK_THROWS_AS(openssl::check(0), std::runtime_error);
	CHECK_THROWS_AS(openssl::check(-1), std::runtime_error);
}

TEST(tls, check_message) {
	openssl::init();
	try {
		openssl::check(0, "plain");
		FAIL("expected exception");
	} catch (const std::runtime_error &e) {
		CHECK_EQ(string(e.what()), string("plain")); // empty error queue: message only
	}

	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);
	try {
		openssl::check(0, "queued");
		FAIL("expected exception");
	} catch (const std::runtime_error &e) {
		const string what = e.what();
		CHECK(what.rfind("queued: ", 0) == 0);
		CHECK(what.find("bad length") != string::npos);
	}
	CHECK_EQ(ERR_peek_error(), 0ul); // the queue is cleared

	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);
	CHECK(openssl::check(1)); // cleared on success too
	CHECK_EQ(ERR_peek_error(), 0ul);
}

TEST(tls, check_error) {
	CHECK(openssl::check_error(SSL_ERROR_NONE));
	CHECK(!openssl::check_error(SSL_ERROR_WANT_READ));
	CHECK(!openssl::check_error(SSL_ERROR_WANT_WRITE));
	CHECK_THROWS_AS(openssl::check_error(SSL_ERROR_ZERO_RETURN), std::runtime_error);
	CHECK_THROWS_AS(openssl::check_error(SSL_ERROR_SYSCALL), std::runtime_error);
	CHECK_THROWS_AS(openssl::check_error(SSL_ERROR_SSL), std::runtime_error);
}

TEST(tls, check_error_messages) {
	openssl::init();
	auto what = [](auto &&func) -> string {
		try {
			func();
		} catch (const std::runtime_error &e) {
			return e.what();
		}
		return {};
	};
	CHECK_EQ(what([]() { openssl::check_error(SSL_ERROR_ZERO_RETURN, "m"); }),
	         string("m: peer closed connection"));
	CHECK_EQ(what([]() { openssl::check_error(SSL_ERROR_SYSCALL, "m"); }),
	         string("m: fatal I/O error"));
	CHECK_EQ(what([]() { openssl::check_error(SSL_ERROR_SSL, "m"); }), string("m"));

	auto ctx = newContext();
	SSL *ssl = SSL_new(ctx.get());
	CHECK_EQ(what([ssl]() { openssl::check_error(SSL_ERROR_SYSCALL, "m", ssl); }),
	         string("m: fatal I/O error (want=nothing)"));

	// Drive the handshake on memory BIOs: the client then wants to read
	SSL_set_bio(ssl, BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem()));
	SSL_set_connect_state(ssl);
	CHECK_LE(SSL_do_handshake(ssl), 0);
	CHECK_EQ(what([ssl]() { openssl::check_error(SSL_ERROR_SYSCALL, "m", ssl); }),
	         string("m: fatal I/O error (want=reading)"));
	SSL_free(ssl);

	// A BIO pair too small for the ClientHello: the client then wants to write
	ssl = SSL_new(ctx.get());
	BIO *internal = nullptr, *network = nullptr;
	CHECK_EQ(BIO_new_bio_pair(&internal, 1, &network, 1), 1);
	SSL_set_bio(ssl, internal, internal);
	SSL_set_connect_state(ssl);
	CHECK_LE(SSL_do_handshake(ssl), 0);
	CHECK_EQ(what([ssl]() { openssl::check_error(SSL_ERROR_SYSCALL, "m", ssl); }),
	         string("m: fatal I/O error (want=writing)"));
	SSL_free(ssl);
	BIO_free(network);

	// A server suspended by its ClientHello callback: no name for that state, the number is used
	auto serverCtx = newContext();
	SSL_CTX_set_client_hello_cb(
	    serverCtx.get(), [](SSL *, int *, void *) { return int(SSL_CLIENT_HELLO_RETRY); }, nullptr);
	SSL *client = SSL_new(ctx.get());
	BIO *clientOut = BIO_new(BIO_s_mem());
	SSL_set_bio(client, BIO_new(BIO_s_mem()), clientOut);
	SSL_set_connect_state(client);
	SSL_do_handshake(client);
	SSL *server = SSL_new(serverCtx.get());
	BIO *serverIn = BIO_new(BIO_s_mem());
	char *hello = nullptr;
	long helloLen = BIO_get_mem_data(clientOut, &hello);
	BIO_write(serverIn, hello, int(helloLen));
	SSL_set_bio(server, serverIn, BIO_new(BIO_s_mem()));
	SSL_set_accept_state(server);
	CHECK_LE(SSL_do_handshake(server), 0);
	CHECK_EQ(SSL_want(server), SSL_CLIENT_HELLO_CB);
	CHECK_EQ(what([server]() { openssl::check_error(SSL_ERROR_SYSCALL, "m", server); }),
	         "m: fatal I/O error (want=" + std::to_string(SSL_CLIENT_HELLO_CB) + ")");
	SSL_free(server);
	SSL_free(client);

	ERR_raise(ERR_LIB_SSL, SSL_R_BAD_LENGTH);
	const string message = what([]() { openssl::check_error(SSL_ERROR_SSL, "m"); });
	CHECK(message.rfind("m: ", 0) == 0);
	CHECK(message.find("bad length") != string::npos);
	CHECK_EQ(ERR_peek_error(), 0ul);
}

TEST(tls, BIO_new_from_file) {
	const string content = "hello\nworld\n";
	const string path = writeTempFile(content);
	BIO *bio = openssl::BIO_new_from_file(path);
	CHECK(bio != nullptr);
	CHECK_EQ(readBio(bio), content);
	BIO_free(bio);
	std::remove(path.c_str());
}

TEST(tls, BIO_new_from_file_large) {
	// Larger than the internal read buffer and not a multiple of it, with binary bytes
	string content(3 * 4096 + 123, '\0');
	for (size_t i = 0; i < content.size(); ++i)
		content[i] = char(i * 31 + 7);
	const string path = writeTempFile(content);
	BIO *bio = openssl::BIO_new_from_file(path);
	CHECK(bio != nullptr);
	CHECK(readBio(bio) == content);
	BIO_free(bio);
	std::remove(path.c_str());
}

TEST(tls, BIO_new_from_file_empty) {
	const string path = writeTempFile("");
	BIO *bio = openssl::BIO_new_from_file(path);
	CHECK(bio != nullptr);
	CHECK(readBio(bio).empty());
	BIO_free(bio);
	std::remove(path.c_str());
}

TEST(tls, BIO_new_from_file_missing) {
	CHECK(openssl::BIO_new_from_file("/nonexistent/file.pem") == nullptr);
	CHECK(openssl::BIO_new_from_file("") == nullptr);
}

TEST(tls, SSL_CTX_add_cert_to_store_from_pem) {
	auto ctx = newContext();
	const string first = certificatePem("unit-a");
	const string second = certificatePem("unit-b");
	openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), first + second);
	CHECK_EQ(storeSize(ctx.get()), 2);
}

TEST(tls, SSL_CTX_add_cert_to_store_from_pem_duplicate) {
	auto ctx = newContext();
	const string pem = certificatePem("unit-dup");
	openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), pem);
	CHECK_NOTHROW(openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), pem + pem));
	CHECK_EQ(storeSize(ctx.get()), 1);
}

TEST(tls, SSL_CTX_add_cert_to_store_from_pem_crl) {
	auto ctx = newContext();
	openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), crlPem());
	CHECK_EQ(storeSize(ctx.get()), 1);
}

TEST(tls, SSL_CTX_add_cert_to_store_from_pem_duplicateCrl) {
	auto ctx = newContext();
	const string pem = crlPem();
	openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), pem);
	CHECK_NOTHROW(openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), pem));
	CHECK_EQ(storeSize(ctx.get()), 1);
}

TEST(tls, SSL_CTX_add_cert_to_store_from_pem_garbage) {
	auto ctx = newContext();
	// Text without any PEM block parses as an empty list
	CHECK_NOTHROW(openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), ""));
	CHECK_NOTHROW(openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), "garbage"));
	CHECK_EQ(storeSize(ctx.get()), 0);
	// A malformed PEM block is an error
	CHECK_THROWS_AS(
	    openssl::SSL_CTX_add_cert_to_store_from_pem(
	        ctx.get(), "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n"),
	    std::runtime_error);
	const string pem = certificatePem("unit-trunc");
	CHECK_THROWS_AS(
	    openssl::SSL_CTX_add_cert_to_store_from_pem(ctx.get(), pem.substr(0, pem.size() / 2)),
	    std::runtime_error);
	CHECK_EQ(storeSize(ctx.get()), 0);
}

#endif
