/**
 * Copyright (c) 2026 Henry Ruhs
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "unit.hpp"

#include "impl/certificate.hpp"
#include "impl/threadpool.hpp"

#if !USE_GNUTLS && !USE_MBEDTLS

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <regex>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace rtc;
using namespace rtc::impl;
using namespace std::chrono_literals;

using Algorithm = CertificateFingerprint::Algorithm;

namespace {

struct Pems {
	string cert;
	string key;
};

Pems toPems(const Certificate &certificate);

// Generating keys is slow under sanitizers: generate once and keep the PEM only, since a
// Certificate holds an init token that would keep the library initialized forever
Certificate ecdsa() {
	static const Pems pems = toPems(Certificate::Generate(CertificateType::Ecdsa, "unit-ecdsa"));
	return Certificate::FromString(pems.cert, pems.key);
}

Certificate rsa() {
	static const Pems pems = toPems(Certificate::Generate(CertificateType::Rsa, "unit-rsa"));
	return Certificate::FromString(pems.cert, pems.key);
}

string toPem(X509 *x509) {
	BIO *bio = BIO_new(BIO_s_mem());
	PEM_write_bio_X509(bio, x509);
	char *data = nullptr;
	long size = BIO_get_mem_data(bio, &data);
	string pem(data, size_t(size));
	BIO_free(bio);
	return pem;
}

string toPem(EVP_PKEY *pkey, const string &pass = "") {
	BIO *bio = BIO_new(BIO_s_mem());
	if (pass.empty())
		PEM_write_bio_PrivateKey(bio, pkey, nullptr, nullptr, 0, nullptr, nullptr);
	else
		PEM_write_bio_PrivateKey(bio, pkey, EVP_aes_128_cbc(),
		                         reinterpret_cast<const unsigned char *>(pass.data()),
		                         int(pass.size()), nullptr, nullptr);
	char *data = nullptr;
	long size = BIO_get_mem_data(bio, &data);
	string pem(data, size_t(size));
	BIO_free(bio);
	return pem;
}

string certPem(const Certificate &certificate) {
	return toPem(std::get<0>(certificate.credentials()));
}
string keyPem(const Certificate &certificate, const string &pass = "") {
	return toPem(std::get<1>(certificate.credentials()), pass);
}

Pems toPems(const Certificate &certificate) { return {certPem(certificate), keyPem(certificate)}; }

string commonName(X509 *x509) {
	char buffer[256] = {};
	X509_NAME_get_text_by_NID(X509_get_subject_name(x509), NID_commonName, buffer, sizeof(buffer));
	return buffer;
}

// Independent fingerprint computation over the DER encoding
string referenceFingerprint(X509 *x509, const EVP_MD *md) {
	unsigned char *der = nullptr;
	int derLen = i2d_X509(x509, &der);
	unsigned char digest[EVP_MAX_MD_SIZE];
	unsigned int digestLen = 0;
	EVP_Digest(der, size_t(derLen), digest, &digestLen, md, nullptr);
	OPENSSL_free(der);
	static const char *hex = "0123456789ABCDEF";
	string out;
	for (unsigned int i = 0; i < digestLen; ++i) {
		if (i)
			out += ':';
		out += hex[digest[i] >> 4];
		out += hex[digest[i] & 0x0F];
	}
	return out;
}

bool isFingerprintFormat(const string &value, size_t bytes) {
	static const std::regex pattern("^[0-9A-F]{2}(:[0-9A-F]{2})*$");
	return value.size() == bytes * 3 - 1 && std::regex_match(value, pattern);
}

// Temporary file removed on destruction
class TempFile {
public:
	explicit TempFile(const string &content) {
		char name[] = "/tmp/rtc-unit-certificate-XXXXXX";
		int fd = ::mkstemp(name);
		if (fd < 0)
			throw std::runtime_error("mkstemp failed");
		::close(fd);
		mPath = name;
		std::ofstream(mPath, std::ios::binary) << content;
	}
	~TempFile() { std::remove(mPath.c_str()); }
	const string &path() const { return mPath; }

private:
	string mPath;
};

// Occupy every worker of the thread pool until release() is called
class PoolBlocker {
public:
	PoolBlocker() : mReleased(mPromise.get_future().share()) {
		const int count = ThreadPool::Instance().count();
		std::atomic<int> started = 0;
		for (int i = 0; i < count; ++i)
			mFutures.push_back(ThreadPool::Instance().enqueue([this, &started]() {
				++started;
				mReleased.wait();
			}));
		while (started < count)
			std::this_thread::yield();
	}
	~PoolBlocker() { release(); }

	void release() {
		if (!std::exchange(mDone, true))
			mPromise.set_value();
		for (auto &f : mFutures)
			f.wait();
	}

private:
	std::promise<void> mPromise;
	std::shared_future<void> mReleased;
	std::vector<std::future<void>> mFutures;
	bool mDone = false;
};

} // namespace

TEST(Certificate, FromString) {
	const auto original = ecdsa();
	auto imported = Certificate::FromString(certPem(original), keyPem(original));
	CHECK_EQ(imported.fingerprint().value, original.fingerprint().value);
	CHECK(imported.chain().empty());
	CHECK_EQ(EVP_PKEY_eq(std::get<1>(imported.credentials()), std::get<1>(original.credentials())),
	         1);
}

TEST(Certificate, FromString_rsa) {
	const auto original = rsa();
	auto imported = Certificate::FromString(certPem(original), keyPem(original));
	CHECK_EQ(imported.fingerprint().value, original.fingerprint().value);
}

TEST(Certificate, FromString_chain) {
	const auto leaf = ecdsa();
	const auto intermediate = rsa();
	auto imported = Certificate::FromString(certPem(leaf) + certPem(intermediate) + certPem(leaf),
	                                        keyPem(leaf));
	CHECK_EQ(imported.fingerprint().value, leaf.fingerprint().value);
	auto chain = imported.chain();
	CHECK_EQ(chain.size(), size_t(2));
	CHECK_EQ(make_fingerprint(chain[0], Algorithm::Sha256), intermediate.fingerprint().value);
	CHECK_EQ(make_fingerprint(chain[1], Algorithm::Sha256), leaf.fingerprint().value);
}

TEST(Certificate, FromString_garbage) {
	const string key = keyPem(ecdsa());
	CHECK_THROWS_AS(Certificate::FromString("", key), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromString("not a certificate", key), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromString(string(1 << 16, '\0'), key), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromString("-----BEGIN CERTIFICATE-----\nAAAA\n"
	                                        "-----END CERTIFICATE-----\n",
	                                        key),
	                std::invalid_argument);
}

TEST(Certificate, FromString_truncated) {
	const string cert = certPem(ecdsa());
	const string key = keyPem(ecdsa());
	for (size_t len : {size_t(10), cert.size() / 2, cert.size() - 30})
		CHECK_THROWS_AS(Certificate::FromString(cert.substr(0, len), key), std::invalid_argument);
	for (size_t len : {size_t(0), size_t(10), key.size() / 2, key.size() - 30})
		CHECK_THROWS_AS(Certificate::FromString(cert, key.substr(0, len)), std::invalid_argument);
}

TEST(Certificate, FromString_corruptedBody) {
	// Flip characters in the base64 body: must be rejected or yield a different certificate
	const string cert = certPem(ecdsa());
	const string key = keyPem(ecdsa());
	const string fingerprint = ecdsa().fingerprint().value;
	const size_t begin = cert.find('\n') + 1;
	for (size_t i = begin; i < cert.size() - 30; i += 7) {
		string corrupted = cert;
		corrupted[i] = corrupted[i] == 'A' ? 'B' : 'A';
		try {
			auto c = Certificate::FromString(corrupted, key);
			CHECK(c.fingerprint().value != fingerprint);
		} catch (const std::invalid_argument &) {
		}
	}
}

TEST(Certificate, FromString_mismatchedKey) {
	// The key is not checked against the certificate on import (current behavior)
	auto mixed = Certificate::FromString(certPem(ecdsa()), keyPem(rsa()));
	CHECK_EQ(mixed.fingerprint().value, ecdsa().fingerprint().value);
	CHECK_EQ(
	    X509_check_private_key(std::get<0>(mixed.credentials()), std::get<1>(mixed.credentials())),
	    0);
}

TEST(Certificate, FromString_keyAsCertificate) {
	CHECK_THROWS_AS(Certificate::FromString(keyPem(ecdsa()), certPem(ecdsa())),
	                std::invalid_argument);
}

TEST(Certificate, FromFile) {
	TempFile cert(certPem(ecdsa()));
	TempFile key(keyPem(ecdsa()));
	auto imported = Certificate::FromFile(cert.path(), key.path());
	CHECK_EQ(imported.fingerprint().value, ecdsa().fingerprint().value);
	CHECK(imported.chain().empty());
}

TEST(Certificate, FromFile_chain) {
	TempFile cert(certPem(ecdsa()) + certPem(rsa()));
	TempFile key(keyPem(ecdsa()));
	auto imported = Certificate::FromFile(cert.path(), key.path());
	CHECK_EQ(imported.chain().size(), size_t(1));
}

TEST(Certificate, FromFile_encryptedKey) {
	TempFile cert(certPem(ecdsa()));
	TempFile key(keyPem(ecdsa(), "secret"));
	auto imported = Certificate::FromFile(cert.path(), key.path(), "secret");
	CHECK_EQ(imported.fingerprint().value, ecdsa().fingerprint().value);
	CHECK_THROWS_AS(Certificate::FromFile(cert.path(), key.path(), "wrong"), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile(cert.path(), key.path(), ""), std::invalid_argument);
}

TEST(Certificate, FromFile_longPassword) {
	// The password callback must not report more bytes than the buffer it was given
	const string pass(2000, 'p');
	TempFile cert(certPem(ecdsa()));
	TempFile key(keyPem(ecdsa(), pass));
	try {
		auto imported = Certificate::FromFile(cert.path(), key.path(), pass);
		CHECK_EQ(imported.fingerprint().value, ecdsa().fingerprint().value);
	} catch (const std::invalid_argument &) {
		// Rejecting an over-long password is acceptable too
	}
}

TEST(Certificate, FromFile_missing) {
	TempFile cert(certPem(ecdsa()));
	TempFile key(keyPem(ecdsa()));
	CHECK_THROWS_AS(Certificate::FromFile("/nonexistent/cert.pem", key.path()),
	                std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile(cert.path(), "/nonexistent/key.pem"),
	                std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile("", ""), std::invalid_argument);
}

TEST(Certificate, FromFile_garbage) {
	TempFile cert(certPem(ecdsa()));
	TempFile key(keyPem(ecdsa()));
	TempFile garbage("garbage\n");
	TempFile empty("");
	CHECK_THROWS_AS(Certificate::FromFile(garbage.path(), key.path()), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile(empty.path(), key.path()), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile(cert.path(), garbage.path()), std::invalid_argument);
	CHECK_THROWS_AS(Certificate::FromFile(cert.path(), empty.path()), std::invalid_argument);
	// A directory opens but reads nothing
	CHECK_THROWS_AS(Certificate::FromFile("/tmp", key.path()), std::invalid_argument);
}

TEST(Certificate, Generate) {
	auto certificate = Certificate::Generate(CertificateType::Ecdsa, "unit-test");
	auto [x509, pkey] = certificate.credentials();
	CHECK(x509 != nullptr);
	CHECK(pkey != nullptr);
	CHECK_EQ(EVP_PKEY_base_id(pkey), EVP_PKEY_EC);
	CHECK_EQ(EVP_PKEY_bits(pkey), 256);
	CHECK_EQ(commonName(x509), string("unit-test"));
	CHECK_EQ(X509_check_private_key(x509, pkey), 1);
	// Self-signed
	CHECK_EQ(X509_verify(x509, pkey), 1);
	CHECK_EQ(X509_NAME_cmp(X509_get_subject_name(x509), X509_get_issuer_name(x509)), 0);
	// Valid now, for about a year
	CHECK_LT(X509_cmp_current_time(X509_get0_notBefore(x509)), 0);
	CHECK_GT(X509_cmp_current_time(X509_get0_notAfter(x509)), 0);
	CHECK(certificate.chain().empty());
}

TEST(Certificate, Generate_default) {
	auto certificate = Certificate::Generate(CertificateType::Default, "default");
	CHECK_EQ(EVP_PKEY_base_id(std::get<1>(certificate.credentials())), EVP_PKEY_EC);
}

TEST(Certificate, Generate_rsa) {
	const auto certificate = rsa();
	auto [x509, pkey] = certificate.credentials();
	CHECK_EQ(EVP_PKEY_base_id(pkey), EVP_PKEY_RSA);
	CHECK_EQ(EVP_PKEY_bits(pkey), 2048);
	CHECK_EQ(commonName(x509), string("unit-rsa"));
	CHECK_EQ(X509_verify(x509, pkey), 1);
}

TEST(Certificate, Generate_uniqueSerialsAndKeys) {
	auto a = Certificate::Generate(CertificateType::Ecdsa, "a");
	auto b = Certificate::Generate(CertificateType::Ecdsa, "a");
	CHECK(a.fingerprint().value != b.fingerprint().value);
	CHECK(ASN1_INTEGER_cmp(X509_get_serialNumber(std::get<0>(a.credentials())),
	                       X509_get_serialNumber(std::get<0>(b.credentials()))) != 0);
}

TEST(Certificate, Generate_commonNames) {
	CHECK_EQ(commonName(std::get<0>(
	             Certificate::Generate(CertificateType::Ecdsa, "\xC3\xA9t\xC3\xA9").credentials())),
	         string("\xC3\xA9t\xC3\xA9"));
	// An empty common name is rejected by OpenSSL
	CHECK_THROWS_AS(Certificate::Generate(CertificateType::Ecdsa, ""), std::runtime_error);
	// A common name longer than the X.520 upper bound (64) is rejected as well
	CHECK_THROWS_AS(Certificate::Generate(CertificateType::Ecdsa, string(65, 'a')),
	                std::runtime_error);
}

TEST(Certificate, Generate_invalidType) {
	CHECK_THROWS_AS(Certificate::Generate(static_cast<CertificateType>(42), "x"),
	                std::invalid_argument);
}

TEST(Certificate, constructor) {
	const auto source = ecdsa();
	auto [x509, pkey] = source.credentials();
	X509_up_ref(x509);
	EVP_PKEY_up_ref(pkey);
	const auto other = rsa();
	X509 *extra = std::get<0>(other.credentials());
	X509_up_ref(extra);
	Certificate certificate(shared_ptr<X509>(x509, X509_free),
	                        shared_ptr<EVP_PKEY>(pkey, EVP_PKEY_free),
	                        {shared_ptr<X509>(extra, X509_free)});
	CHECK(std::get<0>(certificate.credentials()) == x509);
	CHECK(std::get<1>(certificate.credentials()) == pkey);
	CHECK_EQ(certificate.chain(), std::vector<X509 *>{extra});
	CHECK_EQ(certificate.fingerprint().value, source.fingerprint().value);
}

TEST(Certificate, credentials) {
	const auto certificate = ecdsa();
	auto [x509, pkey] = certificate.credentials();
	CHECK(x509 != nullptr);
	CHECK(pkey != nullptr);
	CHECK_EQ(X509_check_private_key(x509, pkey), 1);
}

TEST(Certificate, chain) {
	CHECK(ecdsa().chain().empty());
	auto imported = Certificate::FromString(certPem(ecdsa()) + certPem(rsa()), keyPem(ecdsa()));
	auto chain = imported.chain();
	CHECK_EQ(chain.size(), size_t(1));
	CHECK(chain[0] != nullptr);
}

TEST(certificate, make_fingerprint) {
	const auto certificate = ecdsa();
	X509 *x509 = std::get<0>(certificate.credentials());
	const std::pair<Algorithm, const EVP_MD *> algorithms[] = {
	    {Algorithm::Sha1, EVP_sha1()},     {Algorithm::Sha224, EVP_sha224()},
	    {Algorithm::Sha256, EVP_sha256()}, {Algorithm::Sha384, EVP_sha384()},
	    {Algorithm::Sha512, EVP_sha512()},
	};
	for (const auto &[algorithm, md] : algorithms) {
		const string value = make_fingerprint(x509, algorithm);
		CHECK(isFingerprintFormat(value, CertificateFingerprint::AlgorithmSize(algorithm)));
		CHECK_EQ(value, referenceFingerprint(x509, md));
		CHECK((CertificateFingerprint{algorithm, value}.isValid()));
	}
}

TEST(certificate, make_fingerprint_invalidAlgorithm) {
	const auto certificate = ecdsa();
	X509 *x509 = std::get<0>(certificate.credentials());
	CHECK_THROWS_AS(make_fingerprint(x509, static_cast<Algorithm>(42)), std::invalid_argument);
}

TEST(FutureCertificate, constructor) {
	FutureCertificate empty;
	CHECK_THROWS_AS(empty.get(), std::logic_error);

	auto certificate = std::make_shared<Certificate>(ecdsa());
	FutureCertificate ready(certificate);
	CHECK(ready.get() == certificate);
	CHECK(ready.get() == certificate);
}

TEST(FutureCertificate, get) {
	auto future = make_certificate(CertificateType::Ecdsa);
	auto certificate = future.get();
	CHECK(certificate != nullptr);
	CHECK(future.get() == certificate);                    // same result on every call
	CHECK(FutureCertificate(future).get() == certificate); // copies share the state
}

TEST(FutureCertificate, get_concurrent) {
	auto future = make_certificate(CertificateType::Ecdsa);
	std::vector<std::future<certificate_ptr>> results;
	for (int i = 0; i < 4; ++i)
		results.push_back(std::async(std::launch::async, [future]() { return future.get(); }));
	auto first = results[0].get();
	CHECK(first != nullptr);
	for (size_t i = 1; i < results.size(); ++i)
		CHECK(results[i].get() == first);
}

TEST(FutureCertificate, get_poolBusy) {
	// Issue #1616: get() generates on the calling thread when the pool cannot
	auto token = Init::Instance().token();
	PoolBlocker blocker;
	auto future = make_certificate(CertificateType::Ecdsa);
	auto result = std::async(std::launch::async, [&]() { return future.get(); });
	CHECK(result.wait_for(5s) == std::future_status::ready);
	CHECK(result.get() != nullptr);
}

TEST(certificate, make_certificate) {
	auto certificate = make_certificate().get(); // default type
	CHECK_EQ(EVP_PKEY_base_id(std::get<1>(certificate->credentials())), EVP_PKEY_EC);
	CHECK_EQ(commonName(std::get<0>(certificate->credentials())), string("libdatachannel"));
	CHECK(certificate->fingerprint().isValid());
}

TEST(certificate, make_certificate_rsa) {
	auto certificate = make_certificate(CertificateType::Rsa).get();
	CHECK_EQ(EVP_PKEY_base_id(std::get<1>(certificate->credentials())), EVP_PKEY_RSA);
}

TEST(certificate, make_certificate_invalidType) {
	auto future = make_certificate(static_cast<CertificateType>(42));
	CHECK_THROWS_AS(future.get(), std::invalid_argument);
	CHECK_THROWS_AS(future.get(), std::invalid_argument); // the error is kept
}

TEST(certificate, make_certificate_dropped) {
	// Dropping the future before generation starts cancels the background work
	auto token = Init::Instance().token();
	{
		PoolBlocker blocker;
		for (int i = 0; i < 4; ++i)
			make_certificate(CertificateType::Rsa);
	}
	// The queued tasks find their state gone and return immediately
	auto marker = ThreadPool::Instance().enqueue([]() { return true; });
	CHECK(marker.wait_for(2s) == std::future_status::ready);
}

TEST(Certificate, fingerprint) {
	const auto certificate = ecdsa();
	auto fingerprint = certificate.fingerprint();
	CHECK(fingerprint.algorithm == Algorithm::Sha256);
	CHECK(isFingerprintFormat(fingerprint.value, 32));
	CHECK(fingerprint.isValid());
	CHECK_EQ(fingerprint.value,
	         make_fingerprint(std::get<0>(certificate.credentials()), Algorithm::Sha256));
	CHECK(rsa().fingerprint().value != fingerprint.value);
}

#endif
