//
// MagmaNet — JWT helpers for subscriber sessions.
//
// The portal signs a subscriber in (MSISDN + PIN, see MagmaAccountService) and
// gets back a compact HS256 JWT. MagmaSubscriberJwtAuthFilter verifies the
// same token on the protected routes and lifts the claims into request
// attributes, so no route ever re-reads the bearer token by hand.
//
// Configuration comes from the same `JwtBearer` custom-config block the filter
// uses (config.json / config.yaml):
//   JwtSecurityKey     — HS256 secret
//   JwtIssuer          — value checked by the filter's verifier
//   JwtAudience        — audience claim written into issued tokens
//   JwtExpirationTime  — lifetime in seconds (default 3600)
//

#ifndef DATASUPPORTAPI_JWTUTILS_H
#define DATASUPPORTAPI_JWTUTILS_H

#include <string>

namespace data_support::utils {

    class JwtUtils {
    public:
        struct SubscriberClaims {
            std::string businessId;
            std::string subscriberId;
            std::string msisdn;
            std::string fullName;
            std::string email;
        };

        /**
         * Sign a subscriber session token. Claims:
         *   iss, aud, iat, exp, role=SUBSCRIBER, businessId, subscriberId,
         *   msisdn, fullName, email
         * Empty `fullName`/`email` are written as empty strings (never null) so
         * the filter can always lift them.
         */
        static std::string signSubscriberToken(const SubscriberClaims &claims);

        /**
         * Verify an HS256 subscriber token against the JwtBearer config.
         * Returns the claims on success; `valid` is false otherwise. Accepts
         * tokens with no audience claim (they are rejected only if the config
         * carries one and it does not match — see note in the .cc).
         */
        struct VerifiedSubscriberToken {
            bool valid = false;
            SubscriberClaims claims;
            std::string role;
        };
        static VerifiedSubscriberToken verifySubscriberToken(const std::string &token);

    };

} // namespace data_support::utils

#endif //DATASUPPORTAPI_JWTUTILS_H
