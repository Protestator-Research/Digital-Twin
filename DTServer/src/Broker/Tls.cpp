#include "Broker/Tls.h"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>
#include <vector>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "Logging/Text.h"

namespace DIGITAL_TWIN_SERVER
{
    namespace
    {
        struct BioDeleter
        {
            void operator()(BIO *Bio) const { BIO_free(Bio); }
        };
        struct X509Deleter
        {
            void operator()(X509 *Cert) const { X509_free(Cert); }
        };
        struct PkeyDeleter
        {
            void operator()(EVP_PKEY *Key) const { EVP_PKEY_free(Key); }
        };
        using UniqueBio = std::unique_ptr<BIO, BioDeleter>;
        using UniqueX509 = std::unique_ptr<X509, X509Deleter>;
        using UniquePkey = std::unique_ptr<EVP_PKEY, PkeyDeleter>;

        std::string pathText(const std::filesystem::path &Path)
        {
            return Path.string();
        }

        std::string readFile(std::string_view Option, const std::filesystem::path &Path)
        {
            auto Fail = [&](const std::string &Why) {
                return TlsError(TlsError::Kind::Read,
                                "cannot read " + std::string(Option) + " (" + pathText(Path) + "): " + Why);
            };
            std::error_code Ec;
            if (std::filesystem::is_directory(Path, Ec))
                throw Fail("Is a directory");
            std::ifstream File(Path, std::ios::binary);
            if (!File)
            {
                const int Code = errno != 0 ? errno : ENOENT;
                throw Fail(std::generic_category().message(Code));
            }
            std::string Data((std::istreambuf_iterator<char>(File)), std::istreambuf_iterator<char>());
            if (File.bad())
                throw Fail("read error");
            return Data;
        }

        std::string lastOpenSslError()
        {
            char Buffer[256] = {};
            const unsigned long Code = ERR_peek_last_error();
            ERR_error_string_n(Code, Buffer, sizeof(Buffer));
            return Buffer;
        }

        bool isNoStartLine()
        {
            const unsigned long Code = ERR_peek_last_error();
            return ERR_GET_LIB(Code) == ERR_LIB_PEM && ERR_GET_REASON(Code) == PEM_R_NO_START_LINE;
        }

        bool contains(const std::string &Text, std::string_view Needle)
        {
            return Text.find(Needle) != std::string::npos;
        }

        int noPassword(char *, int, int, void *)
        {
            return 0;
        }

        std::string describeOption(std::string_view Option, const std::filesystem::path &Path)
        {
            return std::string(Option) + " (" + pathText(Path) + ")";
        }

        TlsError configError(const std::filesystem::path &Chain, const std::filesystem::path &Key, const std::string &Why)
        {
            return TlsError(TlsError::Kind::Config, std::string(TlsOptionChain) + " (" + pathText(Chain) + ") and " +
                                                        std::string(TlsOptionKey) + " (" + pathText(Key) +
                                                        ") cannot be used together: " + Why);
        }
    }

    BrokerTls BrokerTls::load(const std::filesystem::path &CertChain, const std::filesystem::path &PrivateKey)
    {
        const std::string ChainPem = readFile(TlsOptionChain, CertChain);
        const std::string KeyPem = readFile(TlsOptionKey, PrivateKey);

        ERR_clear_error();
        std::vector<UniqueX509> Certs;
        {
            UniqueBio Bio(BIO_new_mem_buf(ChainPem.data(), static_cast<int>(ChainPem.size())));
            for (;;)
            {
                UniqueX509 Cert(PEM_read_bio_X509(Bio.get(), nullptr, noPassword, nullptr));
                if (!Cert)
                {
                    if (isNoStartLine())
                    {
                        ERR_clear_error();
                        break;
                    }
                    std::string Why = lastOpenSslError();
                    ERR_clear_error();
                    throw TlsError(TlsError::Kind::Pem, describeOption(TlsOptionChain, CertChain) +
                                                            " is not valid PEM: " + Why);
                }
                Certs.push_back(std::move(Cert));
            }
        }
        if (Certs.empty())
            throw TlsError(TlsError::Kind::NoCertificate,
                           describeOption(TlsOptionChain, CertChain) + " contains no certificate in PEM format");

        if (contains(KeyPem, "BEGIN ENCRYPTED PRIVATE KEY") || contains(KeyPem, "Proc-Type: 4,ENCRYPTED"))
            throw TlsError(TlsError::Kind::EncryptedKey,
                           describeOption(TlsOptionKey, PrivateKey) +
                               " is an encrypted private key, which is not supported: use an unencrypted key "
                               "(PKCS#8, PKCS#1 or SEC1)");

        UniquePkey Key;
        {
            UniqueBio Bio(BIO_new_mem_buf(KeyPem.data(), static_cast<int>(KeyPem.size())));
            Key.reset(PEM_read_bio_PrivateKey(Bio.get(), nullptr, noPassword, nullptr));
        }
        if (!Key)
        {
            const std::string Why = lastOpenSslError();
            ERR_clear_error();
            if (!contains(KeyPem, "PRIVATE KEY-----"))
                throw TlsError(TlsError::Kind::NoPrivateKey,
                               describeOption(TlsOptionKey, PrivateKey) +
                                   " contains no private key in PEM format (PKCS#8, PKCS#1 or SEC1)");
            throw TlsError(TlsError::Kind::Pem,
                           describeOption(TlsOptionKey, PrivateKey) + " is not valid PEM: " + Why);
        }

        auto Context = std::make_shared<boost::asio::ssl::context>(boost::asio::ssl::context::tls_server);
        SSL_CTX *Native = Context->native_handle();
        Context->set_options(boost::asio::ssl::context::default_workarounds | boost::asio::ssl::context::no_sslv2 |
                             boost::asio::ssl::context::no_sslv3 | boost::asio::ssl::context::no_tlsv1 |
                             boost::asio::ssl::context::no_tlsv1_1 | boost::asio::ssl::context::single_dh_use);
        if (SSL_CTX_set_min_proto_version(Native, TLS1_2_VERSION) != 1 ||
            SSL_CTX_set_max_proto_version(Native, TLS1_3_VERSION) != 1)
            throw configError(CertChain, PrivateKey, "cannot restrict the protocol versions");
        // Like rustls: no renegotiation, the server chooses the cipher suite, and TLS 1.2 only with forward secrecy
        // (ECDHE) and an AEAD cipher (AES-GCM, ChaCha20-Poly1305). The TLS 1.3 suites are not affected by the list.
        SSL_CTX_set_options(Native, SSL_OP_NO_RENEGOTIATION | SSL_OP_CIPHER_SERVER_PREFERENCE);
        if (SSL_CTX_set_cipher_list(Native, "ECDHE+AESGCM:ECDHE+CHACHA20") != 1)
        {
            ERR_clear_error();
            throw configError(CertChain, PrivateKey, "cannot restrict the cipher suites");
        }
        SSL_CTX_set_verify(Native, SSL_VERIFY_NONE, nullptr);

        if (SSL_CTX_use_certificate(Native, Certs.front().get()) != 1)
        {
            ERR_clear_error();
            throw configError(CertChain, PrivateKey, "the certificate is not usable");
        }
        for (std::size_t I = 1; I < Certs.size(); ++I)
        {
            // SSL_CTX_add_extra_chain_cert takes over one reference on success
            X509_up_ref(Certs[I].get());
            if (SSL_CTX_add_extra_chain_cert(Native, Certs[I].get()) != 1)
            {
                X509_free(Certs[I].get());
                ERR_clear_error();
                throw configError(CertChain, PrivateKey, "the certificate chain is not usable");
            }
        }
        if (SSL_CTX_use_PrivateKey(Native, Key.get()) != 1 || SSL_CTX_check_private_key(Native) != 1)
        {
            ERR_clear_error();
            throw configError(CertChain, PrivateKey, "the private key does not match the certificate");
        }
        return BrokerTls(std::move(Context));
    }

    std::optional<BrokerTls> BrokerTls::fromOptions(std::string_view CertChain, std::string_view PrivateKey)
    {
        const std::string_view Chain = Text::trim(CertChain);
        const std::string_view Key = Text::trim(PrivateKey);
        if (Chain.empty() && Key.empty())
            return std::nullopt;
        if (Chain.empty())
            throw TlsError(TlsError::Kind::Incomplete, "MQTT TLS needs both " + std::string(TlsOptionChain) + " and " +
                                                           std::string(TlsOptionKey) + ", but only " +
                                                           std::string(TlsOptionKey) + " (" + std::string(Key) + ") is set");
        if (Key.empty())
            throw TlsError(TlsError::Kind::Incomplete, "MQTT TLS needs both " + std::string(TlsOptionChain) + " and " +
                                                           std::string(TlsOptionKey) + ", but only " +
                                                           std::string(TlsOptionChain) + " (" + std::string(Chain) +
                                                           ") is set");
        return load(std::filesystem::path(std::string(Chain)), std::filesystem::path(std::string(Key)));
    }
}
