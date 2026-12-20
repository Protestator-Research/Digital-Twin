// Tests of Tls.h / Tls.cpp: port of the tests of DTServerRust/src/broker/tls.rs.

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "Broker/Tls.h"
#include "Broker/TlsTestSupport.h"

namespace DIGITAL_TWIN_SERVER::Testing
{
    namespace
    {
        // Fixtures made with `openssl` (RSA with `genrsa -traditional`, EC with `ecparam -genkey -noout`), self-signed for
        // CN=localhost; test keys that protect nothing.
        std::string RsaCert() { return testDataFile("rsa_cert.pem"); }
        std::string RsaPkcs1Key() { return testDataFile("rsa_pkcs1_key.pem"); }
        std::string EcCert() { return testDataFile("ec_cert.pem"); }
        std::string EcSec1Key() { return testDataFile("ec_sec1_key.pem"); }

        bool has(const std::string &Text, std::string_view Needle)
        {
            return Text.find(Needle) != std::string::npos;
        }

        /** The kind of the error `Action` throws; fails the test if it does not throw a TlsError. */
        template <typename Action>
        std::pair<TlsError::Kind, std::string> failure(Action Run)
        {
            try
            {
                Run();
            }
            catch (const TlsError &Error)
            {
                return {Error.kind(), Error.what()};
            }
            ADD_FAILURE() << "expected a TlsError";
            return {TlsError::Kind::Config, {}};
        }

        std::string secondLine(const std::string &Pem)
        {
            const std::size_t Start = Pem.find('\n') + 1;
            return Pem.substr(Start, Pem.find('\n', Start) - Start);
        }
    }

    TEST(Tls, LoadsPkcs8Key)
    {
        TempDir Dir("pkcs8");
        const GeneratedCert Pair = generateCert("localhost");
        EXPECT_TRUE(has(Pair.KeyPem, "BEGIN PRIVATE KEY"));
        EXPECT_NO_THROW(BrokerTls::load(Dir.write("fullchain.pem", Pair.CertPem), Dir.write("privkey.pem", Pair.KeyPem)));
    }

    TEST(Tls, LoadsRsaPkcs1Key)
    {
        TempDir Dir("pkcs1");
        ASSERT_TRUE(has(RsaPkcs1Key(), "BEGIN RSA PRIVATE KEY"));
        EXPECT_NO_THROW(BrokerTls::load(Dir.write("fullchain.pem", RsaCert()), Dir.write("privkey.pem", RsaPkcs1Key())));
    }

    TEST(Tls, LoadsSec1EcKey)
    {
        TempDir Dir("sec1");
        ASSERT_TRUE(has(EcSec1Key(), "BEGIN EC PRIVATE KEY"));
        EXPECT_NO_THROW(BrokerTls::load(Dir.write("fullchain.pem", EcCert()), Dir.write("privkey.pem", EcSec1Key())));
    }

    TEST(Tls, LoadsChainWithSeveralCertificates)
    {
        TempDir Dir("chain");
        // the leaf first, then an unrelated certificate as "intermediate", as in a fullchain.pem
        const auto Chain = Dir.write("fullchain.pem", EcCert() + "\n" + RsaCert());
        EXPECT_NO_THROW(BrokerTls::load(Chain, Dir.write("privkey.pem", EcSec1Key())));
    }

    TEST(Tls, NoOptionIsPlainTcp)
    {
        EXPECT_FALSE(BrokerTls::fromOptions("", "").has_value());
        EXPECT_FALSE(BrokerTls::fromOptions("  ", "").has_value());
    }

    TEST(Tls, OnlyOneOptionIsAnError)
    {
        auto [Kind, Text] = failure([] { BrokerTls::fromOptions("chain.pem", ""); });
        EXPECT_EQ(Kind, TlsError::Kind::Incomplete);
        EXPECT_TRUE(has(Text, "instance.mqtt.cert_private_key")) << Text;
        EXPECT_TRUE(has(Text, "only instance.mqtt.cert_chain (chain.pem) is set")) << Text;
        auto [Kind2, Text2] = failure([] { BrokerTls::fromOptions("", "key.pem"); });
        EXPECT_EQ(Kind2, TlsError::Kind::Incomplete);
        EXPECT_TRUE(has(Text2, "only instance.mqtt.cert_private_key (key.pem) is set")) << Text2;
    }

    TEST(Tls, MissingFileNamesOptionAndPath)
    {
        TempDir Dir("missing");
        const auto Chain = Dir.write("fullchain.pem", EcCert());
        const auto Key = Dir.write("privkey.pem", EcSec1Key());
        const auto Missing = Dir.Path / "nope.pem";
        auto [Kind, Text] = failure([&] { BrokerTls::load(Missing, Key); });
        EXPECT_EQ(Kind, TlsError::Kind::Read);
        EXPECT_TRUE(has(Text, "instance.mqtt.cert_chain") && has(Text, "nope.pem")) << Text;
        auto [Kind2, Text2] = failure([&] { BrokerTls::load(Chain, Missing); });
        EXPECT_TRUE(has(Text2, "instance.mqtt.cert_private_key") && has(Text2, "nope.pem")) << Text2;
        // through the options as well
        auto [Kind3, Text3] = failure([&] { BrokerTls::fromOptions(Missing.string(), Key.string()); });
        EXPECT_TRUE(has(Text3, "nope.pem")) << Text3;
    }

    TEST(Tls, DirectoryInsteadOfFileIsAReadError)
    {
        TempDir Dir("isdir");
        auto [Kind, Text] = failure([&] { BrokerTls::load(Dir.Path, Dir.Path); });
        EXPECT_EQ(Kind, TlsError::Kind::Read) << Text;
    }

    TEST(Tls, FileWithoutCertificateOrKeyIsAnError)
    {
        TempDir Dir("nopem");
        const auto Chain = Dir.write("fullchain.pem", EcCert());
        const auto Key = Dir.write("privkey.pem", EcSec1Key());
        const auto Empty = Dir.write("empty.pem", "not a pem file\n");
        auto [Kind, Text] = failure([&] { BrokerTls::load(Empty, Key); });
        EXPECT_EQ(Kind, TlsError::Kind::NoCertificate);
        EXPECT_TRUE(has(Text, "instance.mqtt.cert_chain") && has(Text, "empty.pem")) << Text;
        auto [Kind2, Text2] = failure([&] { BrokerTls::load(Chain, Empty); });
        EXPECT_EQ(Kind2, TlsError::Kind::NoPrivateKey);
        EXPECT_TRUE(has(Text2, "instance.mqtt.cert_private_key") && has(Text2, "empty.pem")) << Text2;
        // a certificate where the key should be, and a key where the chain should be
        EXPECT_EQ(failure([&] { BrokerTls::load(Chain, Chain); }).first, TlsError::Kind::NoPrivateKey);
        EXPECT_EQ(failure([&] { BrokerTls::load(Key, Key); }).first, TlsError::Kind::NoCertificate);
    }

    TEST(Tls, EncryptedKeyIsReportedAsSuch)
    {
        TempDir Dir("encrypted");
        const auto Chain = Dir.write("fullchain.pem", EcCert());
        const auto Pkcs8 = Dir.write("privkey.pem",
                                     "-----BEGIN ENCRYPTED PRIVATE KEY-----\n"
                                     "MIHsMFcGCSqGSIb3DQEFDTBKMCkGCSqGSIb3DQEFDDAcBAhA\n"
                                     "-----END ENCRYPTED PRIVATE KEY-----\n");
        auto [Kind, Text] = failure([&] { BrokerTls::load(Chain, Pkcs8); });
        EXPECT_EQ(Kind, TlsError::Kind::EncryptedKey);
        EXPECT_TRUE(has(Text, "encrypted") && has(Text, "instance.mqtt.cert_private_key") && has(Text, "privkey.pem")) << Text;
        // the traditional format with a Proc-Type header
        const auto Old = Dir.write("old.pem",
                                   "-----BEGIN RSA PRIVATE KEY-----\n"
                                   "Proc-Type: 4,ENCRYPTED\n"
                                   "DEK-Info: AES-128-CBC,0123\n\n"
                                   "AAAA\n"
                                   "-----END RSA PRIVATE KEY-----\n");
        EXPECT_EQ(failure([&] { BrokerTls::load(Chain, Old); }).first, TlsError::Kind::EncryptedKey);
    }

    TEST(Tls, KeyThatDoesNotBelongToTheCertificateIsAnError)
    {
        TempDir Dir("mismatch");
        const auto Chain = Dir.write("fullchain.pem", EcCert());
        const auto Key = Dir.write("privkey.pem", generateCert("localhost").KeyPem);
        auto [Kind, Text] = failure([&] { BrokerTls::load(Chain, Key); });
        EXPECT_EQ(Kind, TlsError::Kind::Config) << Text;
    }

    TEST(Tls, ErrorsNeverContainKeyMaterial)
    {
        TempDir Dir("secret");
        const GeneratedCert Pair = generateCert("localhost");
        const auto Chain = Dir.write("fullchain.pem", Pair.CertPem);
        std::string Broken = Pair.KeyPem;
        Broken.replace(Broken.find("END"), 3, "ENX");
        const auto Key = Dir.write("privkey.pem", Broken);
        const auto Wrong = Dir.write("wrong.pem", EcSec1Key());
        const std::string Body = secondLine(Pair.KeyPem);
        const std::string EcBody = secondLine(EcSec1Key());
        for (const std::string &Text : {failure([&] { BrokerTls::load(Chain, Key); }).second,
                                        failure([&] { BrokerTls::load(Chain, Wrong); }).second})
        {
            EXPECT_FALSE(has(Text, Body) || has(Text, EcBody)) << Text;
        }
    }

    TEST(Tls, ContextSendsTheWholeChainAndRefusesOldProtocols)
    {
        TempDir Dir("context");
        const auto Chain = Dir.write("fullchain.pem", EcCert() + RsaCert());
        const auto Key = Dir.write("privkey.pem", EcSec1Key());
        BrokerTls Tls = BrokerTls::load(Chain, Key);
        SSL_CTX *Native = Tls.context().native_handle();
        EXPECT_EQ(SSL_CTX_get_min_proto_version(Native), TLS1_2_VERSION);
        STACK_OF(X509) *Extra = nullptr;
        SSL_CTX_get_extra_chain_certs(Native, &Extra);
        ASSERT_NE(Extra, nullptr);
        EXPECT_EQ(sk_X509_num(Extra), 1);
    }
}
