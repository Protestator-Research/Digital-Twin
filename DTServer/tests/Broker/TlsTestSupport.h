#pragma once

// Certificates and TLS client contexts for the TLS tests, generated with the OpenSSL API (the Rust tests use rcgen).

#include <boost/asio/ssl.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace DIGITAL_TWIN_SERVER::Testing
{
    /** A self-signed certificate and its private key (PKCS#8 PEM), made for the test. */
    struct GeneratedCert
    {
        std::string CertPem;
        std::string KeyPem;
        /** DER of the certificate, to compare what a client received. */
        std::string CertDer;
    };

    inline GeneratedCert generateCert(const std::string &CommonName, const std::string &DnsName = "localhost")
    {
        auto Fail = [](const char *What) { throw std::runtime_error(std::string("certificate generation failed: ") + What); };
        std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> Key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), EVP_PKEY_free);
        if (!Key)
            Fail("key");
        std::unique_ptr<X509, decltype(&X509_free)> Cert(X509_new(), X509_free);
        X509_set_version(Cert.get(), 2);
        std::uint32_t Serial = 0;
        RAND_bytes(reinterpret_cast<unsigned char *>(&Serial), sizeof(Serial));
        ASN1_INTEGER_set(X509_get_serialNumber(Cert.get()), static_cast<long>(Serial & 0x7FFFFFFF));
        X509_gmtime_adj(X509_getm_notBefore(Cert.get()), -3600);
        X509_gmtime_adj(X509_getm_notAfter(Cert.get()), 3600L * 24 * 30);
        X509_set_pubkey(Cert.get(), Key.get());
        X509_NAME *Name = X509_get_subject_name(Cert.get());
        X509_NAME_add_entry_by_txt(Name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(CommonName.c_str()), -1, -1, 0);
        X509_set_issuer_name(Cert.get(), Name);
        X509V3_CTX Context;
        X509V3_set_ctx_nodb(&Context);
        X509V3_set_ctx(&Context, Cert.get(), Cert.get(), nullptr, nullptr, 0);
        const std::string San = "DNS:" + DnsName;
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> Extension(
            X509V3_EXT_conf_nid(nullptr, &Context, NID_subject_alt_name, San.c_str()), X509_EXTENSION_free);
        if (!Extension || X509_add_ext(Cert.get(), Extension.get(), -1) != 1)
            Fail("subject alternative name");
        if (X509_sign(Cert.get(), Key.get(), EVP_sha256()) == 0)
            Fail("signature");

        GeneratedCert Result;
        auto Read = [](BIO *Bio) {
            char *Data = nullptr;
            const long Size = BIO_get_mem_data(Bio, &Data);
            return std::string(Data, static_cast<std::size_t>(Size));
        };
        {
            std::unique_ptr<BIO, decltype(&BIO_free)> Bio(BIO_new(BIO_s_mem()), BIO_free);
            PEM_write_bio_X509(Bio.get(), Cert.get());
            Result.CertPem = Read(Bio.get());
        }
        {
            std::unique_ptr<BIO, decltype(&BIO_free)> Bio(BIO_new(BIO_s_mem()), BIO_free);
            PEM_write_bio_PrivateKey(Bio.get(), Key.get(), nullptr, nullptr, 0, nullptr, nullptr);
            Result.KeyPem = Read(Bio.get());
        }
        {
            unsigned char *Der = nullptr;
            const int Size = i2d_X509(Cert.get(), &Der);
            if (Size > 0)
                Result.CertDer.assign(reinterpret_cast<char *>(Der), static_cast<std::size_t>(Size));
            OPENSSL_free(Der);
        }
        return Result;
    }

    /** A temporary directory that is removed at the end. */
    class TempDir
    {
    public:
        explicit TempDir(const std::string &Name)
        {
            static std::atomic<int> Counter{0};
#ifdef _WIN32
            const int Pid = _getpid();
#else
            const int Pid = getpid();
#endif
            Path = std::filesystem::temp_directory_path() /
                   ("dt-tls-" + Name + "-" + std::to_string(Pid) + "-" + std::to_string(Counter++));
            std::filesystem::create_directories(Path);
        }
        TempDir(const TempDir &) = delete;
        TempDir &operator=(const TempDir &) = delete;
        ~TempDir()
        {
            std::error_code Ignored;
            std::filesystem::remove_all(Path, Ignored);
        }

        std::filesystem::path write(const std::string &FileName, const std::string &Content) const
        {
            const std::filesystem::path File = Path / FileName;
            std::ofstream Out(File, std::ios::binary);
            Out << Content;
            return File;
        }

        std::filesystem::path Path;
    };

    /** A client context that trusts exactly the given certificates and verifies the server. */
    inline boost::asio::ssl::context clientContextTrusting(const std::string &CertPem)
    {
        boost::asio::ssl::context Context(boost::asio::ssl::context::tls_client);
        Context.set_verify_mode(boost::asio::ssl::verify_peer);
        Context.add_certificate_authority(boost::asio::buffer(CertPem));
        return Context;
    }

    /** The content of a file of the Rust test data. */
    inline std::string testDataFile(const std::string &Name)
    {
        std::ifstream In(std::filesystem::path(DT_BROKER_TESTDATA_DIR) / Name, std::ios::binary);
        if (!In)
            throw std::runtime_error("test data file not found: " + Name);
        return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    }
}
