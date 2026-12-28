#pragma once

// TLS for the MQTT listener: loads the certificate chain and the private key from PEM files (as Let's Encrypt / certbot
// write them) and holds the server side TLS context. Port of DTServerRust/src/broker/tls.rs. TLS 1.2 and 1.3, no
// client certificates, the whole chain is sent. The handshake itself is done by the connection (Connection.cpp).

#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <boost/asio/ssl/context.hpp>

namespace DIGITAL_TWIN_SERVER
{
    /** Name of the option of the certificate chain, as it appears in error messages. */
    inline constexpr std::string_view TlsOptionChain = "instance.mqtt.cert_chain";
    /** Name of the option of the private key, as it appears in error messages. */
    inline constexpr std::string_view TlsOptionKey = "instance.mqtt.cert_private_key";

    /** Why the TLS setup of the broker failed. Messages name the option and the path and never contain key material. */
    class TlsError : public std::runtime_error
    {
    public:
        enum class Kind
        {
            /** Only one of the two options is set. */
            Incomplete,
            /** A file cannot be read. */
            Read,
            /** The chain file contains no certificate in PEM format. */
            NoCertificate,
            /** The key file contains no private key in PEM format. */
            NoPrivateKey,
            /** The key is password protected. */
            EncryptedKey,
            /** A file is not valid PEM. */
            Pem,
            /** Chain and key cannot be used together (or the TLS library refuses them). */
            Config
        };

        TlsError(Kind ErrorKind, std::string Message) : std::runtime_error(std::move(Message)), ErrorKind(ErrorKind) {}
        Kind kind() const { return ErrorKind; }

    private:
        Kind ErrorKind;
    };

    /** TLS server settings of the broker: what BrokerOptions::Tls takes. Cheap to copy (shared context). */
    class BrokerTls
    {
    public:
        /**
         * Loads the PEM files. The key may be PKCS#8, RSA PKCS#1 or SEC1 EC. The files are read once, so a renewed
         * certificate needs a new broker. Throws TlsError.
         */
        static BrokerTls load(const std::filesystem::path &CertChain, const std::filesystem::path &PrivateKey);

        /**
         * Reads the two options: both empty gives nullopt (plain TCP), both set loads the files, only one is an
         * error (TlsError::Kind::Incomplete). White space only counts as empty.
         */
        static std::optional<BrokerTls> fromOptions(std::string_view CertChain, std::string_view PrivateKey);

        /** The context the handshakes use. */
        boost::asio::ssl::context &context() const { return *Context; }

    private:
        explicit BrokerTls(std::shared_ptr<boost::asio::ssl::context> Context) : Context(std::move(Context)) {}

        std::shared_ptr<boost::asio::ssl::context> Context;
    };
}
