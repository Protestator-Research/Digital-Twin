#pragma once

// Accepted deviation from the Rust API: a peer address that is an IPv4-mapped IPv6 address (`::ffff:1.2.3.4`, a dual-stack
// listener) is normalised to the IPv4 address before the login throttle sees it, so one client cannot hold two buckets.
// Rust uses the address as the socket reports it.

// HTTP Basic authentication of the REST API with the same check as the MQTT clients: the user name and password go to
// the Authenticator of the broker (the SysMLv2 backend, with its cache), behind the broker's own LoginThrottle used the
// same way as the MQTT side uses it: a user name or a client address with too many failures is refused without a
// check, and only a few checks of one address run at the same time. It is one instance for both protocols, so the
// failure budget is not doubled and a user name blocked over MQTT is blocked here.
//
// The client address is the peer address of the connection. Behind a reverse proxy that is the proxy for every
// request, so all users would share one address (and one failure budget); with `run.api.behind_proxy` the address is
// taken from the `X-Forwarded-For` header instead, see clientIp().
//
// The pending-check guard of the throttle is held only while the credentials are verified, not while the request is
// served. Requests without a usable `Authorization` header are answered 401 and counted nowhere.
//
// It is only set up when MQTT authentication is enabled. There is no authorization beyond that: every user who may log
// in can read the whole history, as every MQTT client can read every topic.
//
// Basic authentication sends the password with every request. Without TLS (which this server does not provide) it is
// readable on the network: bind the API to localhost or put it behind a TLS terminating reverse proxy.
//
// Port of DTServerRust/src/api/auth.rs. check() BLOCKS (the authenticator does): the router calls it on a worker
// thread, never on the thread of the I/O.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/ip/address.hpp>

#include "Api/HttpTypes.h"
#include "Auth/Authenticator.h"
#include "Auth/LoginThrottle.h"

namespace DIGITAL_TWIN_SERVER
{
    /** A check that takes longer is answered as "unavailable". */
    inline constexpr std::chrono::seconds API_AUTH_CHECK_TIMEOUT{10};

    /** User name and password of an `Authorization: Basic ...` header value. nullopt if it is something else or malformed. */
    std::optional<std::pair<std::string, std::vector<std::uint8_t>>> parseBasic(std::string_view Header);

    /**
     * The address a request is throttled by. With `BehindProxy` off it is `Peer`, and the header is ignored (a client can
     * send any header). With it on it is the LAST (rightmost) entry of `X-Forwarded-For`: the one the trusted proxy itself
     * appended, which the client cannot influence; entries to its left are whatever the client or earlier hops claimed.
     * Several header lines count as one comma separated list. If the header is missing, or that entry is not an
     * address, it falls back to `Peer`.
     */
    boost::asio::ip::address clientIp(const ApiRequest &Request, const boost::asio::ip::address &Peer, bool BehindProxy);

    /** An address as it can appear in `X-Forwarded-For`: `1.2.3.4`, `1.2.3.4:5678`, `2001:db8::1`, `[2001:db8::1]` or `[2001:db8::1]:5678`. */
    std::optional<boost::asio::ip::address> parseForwardedAddress(std::string_view Text);

    /** The check of the credentials of the API requests. */
    class BasicAuth
    {
    public:
        /** `Throttle` should be the one of the broker. `BehindProxy`: see clientIp(). */
        BasicAuth(std::shared_ptr<Authenticator> Auth, std::shared_ptr<LoginThrottle> Throttle, bool BehindProxy);

        /**
         * Lets a request pass if its credentials are accepted. Throws ApiError::Unauthorized (missing, malformed or wrong
         * credentials, or blocked by the throttle) or ApiError::AuthUnavailable (the check cannot decide, or too many
         * checks of the address are running).
         */
        void require(const ApiRequest &Request, const boost::asio::ip::address &Peer) const;

    private:
        std::shared_ptr<Authenticator> Authenticator_;
        std::shared_ptr<LoginThrottle> Throttle;
        bool BehindProxy;
    };
}
