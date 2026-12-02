//
// MagmaNet — subscriber accounts: self-service credentials, login and credits.
//
// A subscriber is identified by MSISDN. They choose a password (verified by a
// one-time code over SMS), which is stored as a bcrypt hash here and projected
// into radius.radcheck as Crypt-Password, so the same credential works at the
// RouterOS login page and through the portal.
//
// They can also choose a short PIN (same SMS-OTP setup). The PIN never reaches
// RADIUS — it is the quick credential for the portal's account surface only,
// and PIN sign-in returns an HS256 JWT consumed by MagmaSubscriberJwtAuthFilter.
//

#ifndef DATASUPPORTAPI_MAGMAACCOUNTSERVICE_H
#define DATASUPPORTAPI_MAGMAACCOUNTSERVICE_H

#include <drogon/drogon.h>
#include <json/json.h>

#include <string>

#include "dto/BaseApiResponse.h"

namespace data_support::services {

    class MagmaRadiusService;
    class MagmaSmsService;

    class MagmaAccountService {
    public:
        MagmaAccountService(MagmaRadiusService &radius, MagmaSmsService &sms)
            : radius_(radius), sms_(sms) {}

        /** Send a 6-digit code to the number. Neutral response either way. */
        drogon::Task<dto::BaseApiResponse> requestPasswordOtp(const std::string &businessId,
                                                              const std::string &msisdn);

        /** Verify the code, set the password, project it into RADIUS, issue a token. */
        drogon::Task<dto::BaseApiResponse> setPassword(const std::string &businessId,
                                                       const std::string &msisdn,
                                                       const std::string &otp,
                                                       const std::string &password);

        /** Verify the code, set the PIN (4-8 digits, never projected into RADIUS), issue a subscriber JWT. */
        drogon::Task<dto::BaseApiResponse> setPin(const std::string &businessId,
                                                  const std::string &msisdn,
                                                  const std::string &otp,
                                                  const std::string &pin);

        /** MSISDN + password login. Optionally logs the device in on the gateway. */
        drogon::Task<dto::BaseApiResponse> login(const std::string &businessId,
                                                 const Json::Value &body);

        /** MSISDN (username) + PIN login. Returns a subscriber JWT (JwtBearer config). */
        drogon::Task<dto::BaseApiResponse> loginWithPin(const std::string &businessId,
                                                        const Json::Value &body);

        /** Profile, bundles, balance and recent debits. */
        drogon::Task<dto::BaseApiResponse> getAccount(const std::string &businessId,
                                                      const std::string &subscriberId);

        /** Support credit: add a bundle without a payment (bonus, fix-up, refund in kind). */
        drogon::Task<dto::BaseApiResponse> creditBundle(const std::string &businessId,
                                                        const std::string &subscriberId,
                                                        const Json::Value &body);

    private:
        MagmaRadiusService &radius_;
        MagmaSmsService &sms_;
    };

} // namespace data_support::services

#endif //DATASUPPORTAPI_MAGMAACCOUNTSERVICE_H
