//
// MagmaNet — subscriber accounts.
//

#include "MagmaAccountService.h"

#include <bcrypt.h>

#include <string>

#include "MagmaAccountRules.h"
#include "MagmaRadiusService.h"
#include "MagmaSettings.h"
#include "MagmaSupport.h"
#include "services/magma_sms/MagmaSmsService.h"
#include "utils/DbUtils.h"
#include "utils/HmacUtils.h"
#include "utils/JwtUtils.h"
#include "utils/PhoneNumberFormatter.h"
#include "utils/RouterOsClient.h"

using namespace drogon;
using namespace data_support::utils;

namespace data_support::services {

    namespace {

        namespace magma = data_support::services::magma;

        constexpr int kOtpTtlSeconds = 300;
        constexpr int kMaxOtpAttempts = 5;
        constexpr int kMaxFailedLogins = 5;
        constexpr int kLockMinutes = 15;
        constexpr int kTokenTtlSeconds = 43200; // 12 hours

        std::string normaliseMsisdn(const std::string &raw) {
            const std::string formatted = PhoneNumberFormatter::formatPhoneNumber(raw);
            return formatted.empty() ? trimCopy(raw) : formatted;
        }

        std::string otpHash(const std::string &msisdn, const std::string &otp) {
            return HmacUtils::hmacSha256Hex(
                MagmaSettings::instance().hmacKey, "otp:" + msisdn + ":" + otp);
        }

        int64_t toInt(const Json::Value &value, int64_t fallback = 0) {
            if (value.isNull()) return fallback;
            if (value.isInt64() || value.isUInt64() || value.isInt() || value.isUInt()) {
                return value.asInt64();
            }
            if (value.isString()) {
                try {
                    return std::stoll(value.asString());
                } catch (...) {
                    return fallback;
                }
            }
            return fallback;
        }

        std::string randomOtp() {
            const auto bytes = HmacUtils::randomBytes(4);
            uint32_t value = 0;
            for (unsigned char byte : bytes) {
                value = (value << 8) | byte;
            }
            const uint32_t otp = value % 1000000U;
            std::string digits = std::to_string(otp);
            while (digits.size() < 6) {
                digits.insert(digits.begin(), '0');
            }
            return digits;
        }

        /** Subscriber row needed by the credential flows, or empty. */
        Task<Json::Value> loadSubscriberRow(const std::string &businessId,
                                            const std::string &msisdn) {
            Json::Value result(Json::objectValue);
            try {
                auto db = app().getDbClient();
                auto rows = co_await db->execSqlCoro(
                    "SELECT id, msisdn, full_name, email, status, password_hash, pin_hash, "
                    "COALESCE(failed_logins,0) AS failed_logins, locked_until, "
                    "otp_hash, otp_expires_at, COALESCE(otp_attempts,0) AS otp_attempts "
                    "FROM magma_subscribers WHERE business_id=$1 AND msisdn=$2 LIMIT 1",
                    businessId, msisdn);
                if (!rows.empty()) {
                    result = jsonRow(rows[0]);
                }
            } catch (const std::exception &e) {
                LOG_ERROR << "[MagmaNet] loadSubscriberRow error: " << e.what();
            }
            co_return result;
        }

        /**
         * Verify the pending SMS OTP for a subscriber row.
         * Returns 0 when the code matches; otherwise a non-zero code:
         * 1 = no code pending, 2 = too many attempts, 3 = expired, 4 = mismatch.
         * A mismatch consumes an attempt; everything else leaves the counter alone.
         */
        Task<int> checkSubscriberOtp(const Json::Value &subscriber,
                                     const std::string &msisdn,
                                     const std::string &otp) {
            if (subscriber["otp_hash"].isNull() || subscriber["otp_expires_at"].isNull()) {
                co_return 1;
            }
            if (toInt(subscriber["otp_attempts"]) >= kMaxOtpAttempts) {
                co_return 2;
            }
            try {
                auto db = app().getDbClient();
                auto expiry = co_await db->execSqlCoro(
                    "SELECT ($1::timestamptz > now()) AS still_valid",
                    subscriber["otp_expires_at"].as<std::string>());
                const bool valid = !expiry.empty() && expiry[0]["still_valid"].as<bool>();
                if (!valid) {
                    co_return 3;
                }
                if (!HmacUtils::secureEquals(otpHash(msisdn, otp),
                                             subscriber["otp_hash"].as<std::string>())) {
                    co_await db->execSqlCoro(
                        "UPDATE magma_subscribers SET otp_attempts=otp_attempts+1 WHERE id=$1",
                        subscriber["id"].as<std::string>());
                    co_return 4;
                }
            } catch (const std::exception &e) {
                LOG_ERROR << "[MagmaNet] checkSubscriberOtp error: " << e.what();
                co_return 1;
            }
            co_return 0;
        }

        /** True while locked_until is in the future. */
        Task<bool> accountLocked(const Json::Value &subscriber) {
            if (subscriber["locked_until"].isNull()) {
                co_return false;
            }
            try {
                auto db = app().getDbClient();
                auto locked = co_await db->execSqlCoro(
                    "SELECT ($1::timestamptz > now()) AS locked",
                    subscriber["locked_until"].as<std::string>());
                co_return !locked.empty() && locked[0]["locked"].as<bool>();
            } catch (const std::exception &e) {
                LOG_ERROR << "[MagmaNet] accountLocked error: " << e.what();
                co_return false;
            }
        }

        /** Shared account lockout budget after a failed credential check. */
        Task<void> registerFailedLogin(const Json::Value &subscriber) {
            try {
                auto db = app().getDbClient();
                const std::string subscriberId = subscriber["id"].as<std::string>();
                const int failures = static_cast<int>(toInt(subscriber["failed_logins"])) + 1;
                if (failures >= kMaxFailedLogins) {
                    co_await db->execSqlCoro(
                        "UPDATE magma_subscribers SET failed_logins=0, "
                        "locked_until=now() + ($2 * interval '1 minute') WHERE id=$1",
                        subscriberId, utils::sqlInt(kLockMinutes));
                } else {
                    co_await db->execSqlCoro(
                        "UPDATE magma_subscribers SET failed_logins=$2 WHERE id=$1",
                        subscriberId, utils::sqlInt(failures));
                }
            } catch (const std::exception &e) {
                LOG_ERROR << "[MagmaNet] registerFailedLogin error: " << e.what();
            }
            co_return;
        }

        /** Sign the subscriber-session JWT consumed by MagmaSubscriberJwtAuthFilter. */
        std::string signSubscriberJwt(const std::string &businessId, const Json::Value &subscriber) {
            data_support::utils::JwtUtils::SubscriberClaims claims;
            claims.businessId = businessId;
            claims.subscriberId = subscriber["id"].as<std::string>();
            claims.msisdn = subscriber["msisdn"].isNull() ? "" : subscriber["msisdn"].as<std::string>();
            claims.fullName = subscriber["full_name"].isNull()
                                  ? "" : subscriber["full_name"].as<std::string>();
            claims.email = subscriber["email"].isNull() ? "" : subscriber["email"].as<std::string>();
            return data_support::utils::JwtUtils::signSubscriberToken(claims);
        }

        /** Bundle-in-force summary appended to the credential responses. */
        Task<void> fillSessionSummary(Json::Value &result, const std::string &subscriberId) {
            const auto bundle = co_await magma::loadBundleInForce(subscriberId);
            const int64_t poolMb = co_await magma::totalRemainingMb(subscriberId);
            result["bundleInForce"] = bundle.valid ? bundle.subscriptionId : "";
            result["planType"] = bundle.valid ? bundle.planType : "";
            result["remainingMb"] = bundle.valid && bundle.unlimited ? -1 : poolMb;
            result["secondsToExpiry"] = bundle.valid ? bundle.secondsToExpiry : 0;
            co_return;
        }

    } // namespace

    Task<dto::BaseApiResponse> MagmaAccountService::requestPasswordOtp(
        const std::string &businessId, const std::string &msisdnRaw) {
        const std::string msisdn = normaliseMsisdn(msisdnRaw);
        if (msisdn.empty()) {
            co_return errorResponse("Enter your phone number");
        }
        const bool allowed = co_await magma::rateLimit("subotp:" + msisdn, 3, 600);
        if (!allowed) {
            co_return errorResponse("Too many codes requested. Try again in a few minutes.");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await loadSubscriberRow(businessId, msisdn);

            // Never reveal whether the number exists: the response is identical
            // either way, and the SMS is simply not sent when there is no account.
            if (!subscriber.empty() && subscriber["status"].as<std::string>() != "CHURNED") {
                const std::string otp = randomOtp();
                co_await db->execSqlCoro(
                    "UPDATE magma_subscribers SET otp_hash=$2, "
                    "otp_expires_at=now() + ($3 * interval '1 second'), otp_attempts=0, "
                    "updated_at=now() WHERE id=$1",
                    subscriber["id"].as<std::string>(), otpHash(msisdn, otp),
                    utils::sqlInt(kOtpTtlSeconds));
                co_await sms_.sendOtp(businessId, msisdn, otp);
            }
            Json::Value result;
            result["msisdn"] = msisdn;
            result["sent"] = true;
            co_return okResponse("If the number has an account, a code has been sent", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] requestPasswordOtp error: " << e.what();
            co_return errorResponse("Unable to send the code");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::setPassword(const std::string &businessId,
                                                                const std::string &msisdnRaw,
                                                                const std::string &otp,
                                                                const std::string &password) {
        const std::string msisdn = normaliseMsisdn(msisdnRaw);
        if (msisdn.empty() || otp.empty()) {
            co_return errorResponse("Phone number and code are required");
        }
        const std::string policy = magma::passwordProblem(password);
        if (!policy.empty()) {
            co_return errorResponse(policy);
        }
        const bool allowed = co_await magma::rateLimit("subpwd:" + msisdn, 6, 600);
        if (!allowed) {
            co_return errorResponse("Too many attempts. Try again later.");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await loadSubscriberRow(businessId, msisdn);
            if (subscriber.empty()) {
                co_return errorResponse("Invalid or expired code");
            }
            const int check = co_await checkSubscriberOtp(subscriber, msisdn, otp);
            if (check == 1) {
                co_return errorResponse("Request a new code");
            }
            if (check == 2) {
                co_return errorResponse("Too many attempts with this code. Request a new one.");
            }
            if (check == 3) {
                co_return errorResponse("Code has expired. Request a new one.");
            }
            if (check != 0) {
                co_return errorResponse("Invalid or expired code");
            }

            const std::string subscriberId = subscriber["id"].as<std::string>();
            co_await db->execSqlCoro(
                "UPDATE magma_subscribers SET password_hash=$2, password_set_at=now(), "
                "failed_logins=0, locked_until=NULL, otp_hash=NULL, otp_expires_at=NULL, "
                "otp_attempts=0, updated_at=now() WHERE id=$1",
                subscriberId, bcrypt::generateHash(password, 8));

            // Same credential the hotspot will use, so project it immediately.
            auto projection = co_await radius_.projectAccount(businessId, subscriberId);

            Json::Value result;
            result["token"] = HmacUtils::signToken(MagmaSettings::instance().hmacKey, businessId,
                                                   subscriberId, "SUBSCRIBER", kTokenTtlSeconds);
            result["subscriberId"] = subscriberId;
            result["msisdn"] = msisdn;
            result["radiusProjected"] = projection.success;
            co_return okResponse("Password set", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] setPassword error: " << e.what();
            co_return errorResponse("Unable to set the password");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::setPin(const std::string &businessId,
                                                           const std::string &msisdnRaw,
                                                           const std::string &otp,
                                                           const std::string &pin) {
        const std::string msisdn = normaliseMsisdn(msisdnRaw);
        if (msisdn.empty() || otp.empty()) {
            co_return errorResponse("Phone number and code are required");
        }
        const std::string policy = magma::pinProblem(pin);
        if (!policy.empty()) {
            co_return errorResponse(policy);
        }
        const bool allowed = co_await magma::rateLimit("subpin:" + msisdn, 6, 600);
        if (!allowed) {
            co_return errorResponse("Too many attempts. Try again later.");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await loadSubscriberRow(businessId, msisdn);
            if (subscriber.empty()) {
                co_return errorResponse("Invalid or expired code");
            }
            const int check = co_await checkSubscriberOtp(subscriber, msisdn, otp);
            if (check == 1) {
                co_return errorResponse("Request a new code");
            }
            if (check == 2) {
                co_return errorResponse("Too many attempts with this code. Request a new one.");
            }
            if (check == 3) {
                co_return errorResponse("Code has expired. Request a new one.");
            }
            if (check != 0) {
                co_return errorResponse("Invalid or expired code");
            }

            const std::string subscriberId = subscriber["id"].as<std::string>();
            // Deliberately NOT projected into RADIUS: 4-8 digits is too weak a
            // hotspot credential. The PIN only guards the portal's account
            // surface; the password remains the network login.
            co_await db->execSqlCoro(
                "UPDATE magma_subscribers SET pin_hash=$2, pin_set_at=now(), "
                "failed_logins=0, locked_until=NULL, otp_hash=NULL, otp_expires_at=NULL, "
                "otp_attempts=0, updated_at=now() WHERE id=$1",
                subscriberId, bcrypt::generateHash(pin, 8));

            Json::Value result;
            result["token"] = signSubscriberJwt(businessId, subscriber);
            result["subscriberId"] = subscriberId;
            result["msisdn"] = msisdn;
            co_return okResponse("PIN set", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] setPin error: " << e.what();
            co_return errorResponse("Unable to set the PIN");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::loginWithPin(const std::string &businessId,
                                                                 const Json::Value &body) {
        // The subscriber's username is their MSISDN (the canonical account
        // identifier everywhere else: RADIUS, the checkout, the hotspot).
        const std::string msisdn =
            normaliseMsisdn(jsonString(body, "username", jsonString(body, "msisdn")));
        const std::string pin = jsonString(body, "pin");
        if (msisdn.empty() || pin.empty()) {
            co_return errorResponse("username and pin are required");
        }
        const bool allowed = co_await magma::rateLimit("subpinlogin:" + msisdn, 8, 600);
        if (!allowed) {
            co_return errorResponse("Too many attempts. Try again in a few minutes.");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await loadSubscriberRow(businessId, msisdn);
            if (subscriber.empty() || subscriber["pin_hash"].isNull()) {
                co_return errorResponse("Invalid username or PIN");
            }
            const std::string subscriberId = subscriber["id"].as<std::string>();
            if (subscriber["status"].as<std::string>() != "ACTIVE") {
                co_return errorResponse("This account is suspended. Contact support.");
            }
            if (co_await accountLocked(subscriber)) {
                co_return errorResponse("Account temporarily locked. Try again in a few minutes.");
            }
            if (!bcrypt::validatePassword(pin, subscriber["pin_hash"].as<std::string>())) {
                co_await registerFailedLogin(subscriber);
                co_return errorResponse("Invalid username or PIN");
            }

            co_await db->execSqlCoro(
                "UPDATE magma_subscribers SET failed_logins=0, locked_until=NULL, "
                "last_seen_at=now() WHERE id=$1", subscriberId);

            Json::Value result;
            result["token"] = signSubscriberJwt(businessId, subscriber);
            result["subscriberId"] = subscriberId;
            result["msisdn"] = msisdn;
            result["name"] = subscriber["full_name"].isNull()
                                 ? "" : subscriber["full_name"].as<std::string>();
            co_await fillSessionSummary(result, subscriberId);
            result["online"] = false;

            co_return okResponse("Signed in", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] PIN login error: " << e.what();
            co_return errorResponse("Unable to sign in");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::login(const std::string &businessId,
                                                          const Json::Value &body) {
        const std::string msisdn = normaliseMsisdn(jsonString(body, "msisdn"));
        const std::string password = jsonString(body, "password");
        if (msisdn.empty() || password.empty()) {
            co_return errorResponse("Phone number and password are required");
        }
        const bool allowed = co_await magma::rateLimit("sublogin:" + msisdn, 8, 600);
        if (!allowed) {
            co_return errorResponse("Too many attempts. Try again in a few minutes.");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await loadSubscriberRow(businessId, msisdn);
            if (subscriber.empty() || subscriber["password_hash"].isNull()) {
                co_return errorResponse("Invalid number or password");
            }
            const std::string subscriberId = subscriber["id"].as<std::string>();
            if (subscriber["status"].as<std::string>() != "ACTIVE") {
                co_return errorResponse("This account is suspended. Contact support.");
            }
            if (co_await accountLocked(subscriber)) {
                co_return errorResponse("Account temporarily locked. Try again in a few minutes.");
            }

            if (!bcrypt::validatePassword(password, subscriber["password_hash"].as<std::string>())) {
                co_await registerFailedLogin(subscriber);
                co_return errorResponse("Invalid number or password");
            }

            co_await db->execSqlCoro(
                "UPDATE magma_subscribers SET failed_logins=0, locked_until=NULL, "
                "last_seen_at=now() WHERE id=$1", subscriberId);

            Json::Value result;
            result["token"] = HmacUtils::signToken(MagmaSettings::instance().hmacKey, businessId,
                                                   subscriberId, "SUBSCRIBER", kTokenTtlSeconds);
            result["subscriberId"] = subscriberId;
            result["msisdn"] = msisdn;
            result["name"] = subscriber["full_name"].isNull()
                                 ? "" : subscriber["full_name"].as<std::string>();

            co_await fillSessionSummary(result, subscriberId);
            result["online"] = false;

            // Optional convenience: log the device in with the password just typed.
            const std::string mac = jsonString(body, "mac");
            const std::string ip = jsonString(body, "ip");
            const std::string zoneCode = jsonString(body, "zoneCode", jsonString(body, "zone"));
            if (!mac.empty() && !zoneCode.empty()) {
                auto gateway = co_await db->execSqlCoro(
                    "SELECT host(d.tunnel_ip) AS tunnel_ip, d.rest_scheme, d.rest_port, "
                    "d.api_username, d.api_secret_ciphertext "
                    "FROM magma_devices d JOIN magma_zones z ON z.id=d.zone_id "
                    "WHERE z.zone_code=$1 AND z.business_id=$2 AND d.role='GATEWAY' "
                    "ORDER BY (d.status='ONLINE') DESC NULLS LAST LIMIT 1",
                    zoneCode, businessId);
                if (!gateway.empty() && !gateway[0]["tunnel_ip"].isNull()) {
                    RouterOsClient client(
                        gateway[0]["rest_scheme"].isNull()
                            ? "http" : gateway[0]["rest_scheme"].as<std::string>(),
                        gateway[0]["tunnel_ip"].as<std::string>(),
                        gateway[0]["rest_port"].isNull() ? 80 : gateway[0]["rest_port"].as<int>(),
                        gateway[0]["api_username"].isNull()
                            ? "" : gateway[0]["api_username"].as<std::string>(),
                        magma::decryptSecret(gateway[0]["api_secret_ciphertext"].isNull()
                                                 ? "" : gateway[0]["api_secret_ciphertext"].as<std::string>()),
                        MagmaSettings::instance().routerOsTimeoutMs / 1000.0);
                    const bool visible = co_await client.hostTableContains(mac, ip);
                    if (!visible) {
                        result["loginMessage"] =
                            "This device is not visible on the network yet. Reconnect to the WiFi and try again.";
                    } else {
                        auto deviceLogin = co_await client.loginHotspotClient(ip, mac, msisdn, password);
                        result["online"] = deviceLogin.ok;
                        if (!deviceLogin.ok) {
                            result["loginMessage"] = "The gateway rejected the login: " + deviceLogin.error;
                        }
                    }
                } else {
                    result["loginMessage"] = "No online gateway for this zone";
                }
            }
            co_return okResponse("Signed in", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] account login error: " << e.what();
            co_return errorResponse("Unable to sign in");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::getAccount(const std::string &businessId,
                                                               const std::string &subscriberId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT id, msisdn, full_name, email, status, kyc_status, home_zone_id, "
                "last_seen_at, password_set_at, pin_set_at, created_at "
                "FROM magma_subscribers WHERE id=$1 AND business_id=$2",
                subscriberId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Account not found");
            }
            Json::Value result = jsonRow(rows[0]);
            result["hasPassword"] = !result["password_set_at"].isNull();
            result["hasPin"] = !result["pin_set_at"].isNull();
            result["bundles"] = co_await magma::listAccountBundles(businessId, subscriberId);

            const auto bundle = co_await magma::loadBundleInForce(subscriberId);
            const int64_t poolMb = co_await magma::totalRemainingMb(subscriberId);
            result["bundleInForce"] = bundle.valid ? bundle.subscriptionId : "";
            result["planType"] = bundle.valid ? bundle.planType : "";
            result["unlimitedActive"] = bundle.valid && bundle.unlimited;
            result["secondsToExpiry"] = bundle.valid ? bundle.secondsToExpiry : 0;
            result["remainingMb"] = bundle.valid && bundle.unlimited ? -1 : poolMb;

            auto debits = co_await db->execSqlCoro(
                "SELECT d.bytes, d.seconds, d.source, d.created_at, d.subscription_id, "
                "p.plan_code, p.name AS plan_name "
                "FROM magma_usage_debits d "
                "LEFT JOIN magma_subscriptions s ON s.id = d.subscription_id "
                "LEFT JOIN magma_data_plans p ON p.id = s.plan_id "
                "WHERE d.subscriber_id=$1 ORDER BY d.created_at DESC LIMIT 20",
                subscriberId);
            result["recentDebits"] = rowsToJson(debits);
            co_return okResponse("Account", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] getAccount error: " << e.what();
            co_return errorResponse("Unable to load the account");
        }
    }

    Task<dto::BaseApiResponse> MagmaAccountService::creditBundle(const std::string &businessId,
                                                                 const std::string &subscriberId,
                                                                 const Json::Value &body) {
        const std::string planId = jsonString(body, "planId");
        if (planId.empty()) {
            co_return errorResponse("planId is required");
        }
        try {
            auto db = app().getDbClient();
            auto subscriber = co_await db->execSqlCoro(
                "SELECT s.id, s.msisdn, s.password_hash, s.pin_hash, "
                "COALESCE(s.home_zone_id, (SELECT z.id FROM magma_zones z "
                "                          WHERE z.business_id=s.business_id "
                "                          ORDER BY z.created_at LIMIT 1)) AS zone_id "
                "FROM magma_subscribers s WHERE s.id=$1 AND s.business_id=$2",
                subscriberId, businessId);
            if (subscriber.empty()) {
                co_return errorResponse("Subscriber not found");
            }
            if (subscriber[0]["zone_id"].isNull()) {
                co_return errorResponse("Create a zone before crediting bundles");
            }
            const std::string zoneId = subscriber[0]["zone_id"].as<std::string>();
            auto plans = co_await db->execSqlCoro(
                "SELECT * FROM magma_data_plans WHERE id=$1 AND business_id=$2", planId, businessId);
            if (plans.empty()) {
                co_return errorResponse("Plan not found");
            }
            const auto &plan = plans[0];
            const std::string planType = plan["plan_type"].as<std::string>();
            const int durationMinutes = plan["duration_minutes"].isNull()
                                            ? 0 : plan["duration_minutes"].as<int>();
            const int64_t capMb = plan["data_cap_mb"].isNull() ? 0 : plan["data_cap_mb"].as<int64_t>();
            const int validityDays = plan["validity_days"].isNull()
                                         ? 1 : plan["validity_days"].as<int>();

            const auto inForce = co_await magma::loadBundleInForce(subscriberId);
            const bool active = !inForce.valid;

            Json::Value snapshot;
            snapshot["plan_id"] = planId;
            snapshot["plan_code"] = plan["plan_code"].as<std::string>();
            snapshot["name"] = plan["name"].as<std::string>();
            snapshot["plan_type"] = planType;
            snapshot["duration_minutes"] = durationMinutes;
            snapshot["data_cap_mb"] = static_cast<int64_t>(capMb);
            snapshot["down_kbps"] = plan["down_kbps"].isNull() ? 0 : plan["down_kbps"].as<int>();
            snapshot["up_kbps"] = plan["up_kbps"].isNull() ? 0 : plan["up_kbps"].as<int>();
            snapshot["price"] = plan["price"].as<std::string>();
            snapshot["source"] = "CREDIT";
            snapshot["note"] = jsonString(body, "note");

            const std::string id = newId();
            auto queued = co_await db->execSqlCoro(
                "SELECT COALESCE(MAX(queue_position),0) + 1 AS next FROM magma_subscriptions "
                "WHERE subscriber_id=$1", subscriberId);
            const int queuePosition = queued.empty() ? 1 : queued[0]["next"].as<int>();

            co_await db->execSqlCoro(
                "INSERT INTO magma_subscriptions (id, business_id, subscriber_id, plan_id, zone_id, "
                "radius_username, radius_secret_ct, status, purchased_minutes, purchased_mb, remaining_mb, "
                "queue_position, starts_at, expires_at, activated_at, plan_snapshot) "
                "VALUES ($1::uuid, $2::uuid, $3::uuid, $4::uuid, $5::uuid, $6, $7, $8, $9, $10, "
                "NULLIF($11::bigint, -1), $12, "
                "CASE WHEN $8='ACTIVE' THEN now() ELSE NULL END, "
                "now() + CASE WHEN $13='TIME' THEN ($14 * interval '1 minute') "
                "             ELSE ($15 * interval '1 day') END, "
                "CASE WHEN $8='ACTIVE' THEN now() ELSE NULL END, $16::jsonb)",
                id, businessId, subscriberId, planId, zoneId,
                "acct:" + id,
                magma::encryptSecret(HmacUtils::randomHex(24)),
                active ? std::string("ACTIVE") : std::string("QUEUED"),
                static_cast<int64_t>(durationMinutes), capMb,
                planType == "VOLUME" ? capMb : static_cast<int64_t>(-1),
                static_cast<int64_t>(queuePosition), planType,
                static_cast<int64_t>(durationMinutes), static_cast<int64_t>(validityDays),
                toJsonString(snapshot));

            // Project: account credential when the subscriber has one, otherwise
            // the legacy per-subscription credential.
            // A subscriber with a password or a PIN owns an account: credits are
            // spent from the shared pool. The PIN itself never reaches RADIUS.
            const bool credentialed = !subscriber[0]["msisdn"].isNull() &&
                                      (!subscriber[0]["password_hash"].isNull() ||
                                       !subscriber[0]["pin_hash"].isNull());
            Json::Value projection;
            if (active) {
                dto::BaseApiResponse projected;
                if (credentialed) {
                    projected = co_await radius_.projectAccount(businessId, subscriberId);
                } else {
                    projected = co_await radius_.projectSubscription(businessId, id);
                }
                projection["ok"] = projected.success;
                projection["message"] = projected.message;
            }

            co_await magma::auditLog(businessId, "STAFF", jsonString(body, "actorId"),
                                     "BUNDLE_CREDITED", "magma_subscriptions", id, snapshot);

            Json::Value result;
            result["subscriptionId"] = id;
            result["status"] = active ? "ACTIVE" : "QUEUED";
            result["projection"] = projection;
            result["balanceMb"] = co_await magma::totalRemainingMb(subscriberId);
            co_return okResponse(active ? "Bundle credited and activated" : "Bundle queued", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] creditBundle error: " << e.what();
            co_return errorResponse("Unable to credit the bundle");
        }
    }

} // namespace data_support::services
