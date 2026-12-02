//
// MagmaNet — JWT helpers for subscriber sessions. See JwtUtils.h.
//

#include "JwtUtils.h"

#include <drogon/HttpAppFramework.h>
#include <jwt-cpp/jwt.h>
#include <json/json.h>

#include <chrono>

using namespace drogon;

namespace data_support::utils {

    namespace {

        struct JwtBearerConfig {
            std::string securityKey;
            std::string issuer;
            std::string audience;
            int expirationSeconds = 3600;
        };

        JwtBearerConfig loadJwtBearerConfig() {
            JwtBearerConfig config;
            const auto customConfig = app().getCustomConfig();
            const auto &bearer = customConfig["JwtBearer"];
            config.securityKey = bearer.get("JwtSecurityKey", "").asString();
            config.issuer = bearer.get("JwtIssuer", "").asString();
            config.audience = bearer.get("JwtAudience", "").asString();
            config.expirationSeconds = bearer.get("JwtExpirationTime", 3600).asInt();
            if (config.expirationSeconds <= 0) {
                config.expirationSeconds = 3600;
            }
            return config;
        }

        template <typename JwtTraits>
        std::string claimOrEmpty(const jwt::decoded_jwt<JwtTraits> &decoded, const char *name) {
            if (!decoded.has_payload_claim(name)) {
                return "";
            }
            const auto claim = decoded.get_payload_claim(name);
            if (claim.get_type() != jwt::json::type::string) {
                return "";
            }
            return claim.as_string();
        }

    } // namespace

    std::string JwtUtils::signSubscriberToken(const SubscriberClaims &claims) {
        const auto config = loadJwtBearerConfig();
        const auto now = std::chrono::system_clock::now();

        auto builder = jwt::create();
        builder.set_issuer(config.issuer)
               .set_issued_at(now)
               .set_expires_at(now + std::chrono::seconds(config.expirationSeconds));
        if (!config.audience.empty()) {
            builder.set_audience(config.audience);
        }
        builder.set_payload_claim("role", jwt::claim(std::string("SUBSCRIBER")));
        builder.set_payload_claim("businessId", jwt::claim(claims.businessId));
        builder.set_payload_claim("subscriberId", jwt::claim(claims.subscriberId));
        builder.set_payload_claim("msisdn", jwt::claim(claims.msisdn));
        builder.set_payload_claim("fullName", jwt::claim(claims.fullName));
        builder.set_payload_claim("email", jwt::claim(claims.email));
        return builder.sign(jwt::algorithm::hs256{config.securityKey});
    }

    JwtUtils::VerifiedSubscriberToken JwtUtils::verifySubscriberToken(const std::string &token) {
        VerifiedSubscriberToken result;
        const auto config = loadJwtBearerConfig();
        if (config.securityKey.empty()) {
            return result;
        }
        try {
            // Deliberately mirrors the filter's verifier: signature + issuer
            // (exp/iat are checked by the default claim verifiers). The audience
            // is not enforced here because tokens issued before JwtAudience was
            // configured must keep working; new tokens carry it anyway.
            auto verifier = jwt::verify()
                                .allow_algorithm(jwt::algorithm::hs256{config.securityKey})
                                .with_issuer(config.issuer);

            auto decoded = jwt::decode(token);
            verifier.verify(decoded);

            result.claims.businessId = claimOrEmpty(decoded, "businessId");
            result.claims.subscriberId = claimOrEmpty(decoded, "subscriberId");
            result.claims.msisdn = claimOrEmpty(decoded, "msisdn");
            result.claims.fullName = claimOrEmpty(decoded, "fullName");
            result.claims.email = claimOrEmpty(decoded, "email");
            result.role = claimOrEmpty(decoded, "role");
            result.valid = !result.claims.subscriberId.empty();
            return result;
        } catch (const std::exception &e) {
            LOG_WARN << "[MagmaNet] subscriber JWT verification failed: " << e.what();
            return result;
        }
    }

} // namespace data_support::utils
