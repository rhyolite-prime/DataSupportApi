//
// MagmaNet — captive-portal API. Every endpoint requires the business
// `ClientId`/`ClientSecret` headers (authenticateAdmin); the tenant is
// resolved from those credentials and never from the request (`?business=`
// and body `business` fields are ignored).
//
// Two checkout flavours:
//   POST /portal/checkout/guest  — credentials required; a device on a LIVE
//        zone of the calling business can purchase without an account.
//        Body carries `msisdn`; a subscriber is found-or-created for the
//        number (profile completed later: email, full name).
//   POST /portal/checkout/ussd   — credentials required (the USSD platform
//        holds them server-side); the MoMo prompt is pushed to the payer's
//        phone and the response carries the message the USSD menu reads out.
//        `mac` is optional (the buyer is on a phone session).
//
// Every checkout flavour accepts an optional `beneficiaryMsisdn` /
// `beneficiaryName`: buy the plan for someone else. The plan is credited to
// the beneficiary's account — existing accounts are topped up, new ones are
// opened — and the buyer pays. A beneficiary (or first-time buyer) with no
// credentials gets a default PIN by SMS after payment.
//   POST /portal/checkout/auth   — credentials + MagmaSubscriberJwtAuthFilter
//        (the HS256 JWT from PIN sign-in or PIN set). Subscriber id, name,
//        email and msisdn are resolved server-side; the body only carries
//        zoneId + planId + device and payment details. The legacy
//        password-login HMAC token is NOT accepted here — it only opens
//        GET /portal/account. The token's business must match the business
//        the credentials resolve to.
//

#ifndef DATASUPPORTAPI_MAGMAPORTALCONTROLLER_H
#define DATASUPPORTAPI_MAGMAPORTALCONTROLLER_H

#include <drogon/HttpController.h>

using namespace drogon;

class MagmaPortalController : public HttpController<MagmaPortalController> {
public:
    static constexpr const char *PREFIX = "/api/v1/magma/portal/";

    METHOD_LIST_BEGIN
    ADD_METHOD_TO(MagmaPortalController::bootstrap, std::string(PREFIX) + "bootstrap", Get, Options);
    ADD_METHOD_TO(MagmaPortalController::plans, std::string(PREFIX) + "plans", Get, Options);
    ADD_METHOD_TO(MagmaPortalController::zoneStatus, std::string(PREFIX) + "status", Get, Options);
    ADD_METHOD_TO(MagmaPortalController::checkoutGuest, std::string(PREFIX) + "checkout/guest", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::checkoutUssd, std::string(PREFIX) + "checkout/ussd", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::checkoutAuth, std::string(PREFIX) + "checkout/auth", Post, Options, "MagmaSubscriberJwtAuthFilter");
    ADD_METHOD_TO(MagmaPortalController::checkoutStatus, std::string(PREFIX) + "checkout/{1}", Get, Options);
    ADD_METHOD_TO(MagmaPortalController::login, std::string(PREFIX) + "checkout/{1}/login", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::redeemVoucher, std::string(PREFIX) + "vouchers/redeem", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::createTicket, std::string(PREFIX) + "tickets", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::accountPasswordRequest, std::string(PREFIX) + "auth/password/request", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::accountPasswordSet, std::string(PREFIX) + "auth/password", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::accountLogin, std::string(PREFIX) + "auth/login", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::pinRequest, std::string(PREFIX) + "auth/pin/request", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::pinSet, std::string(PREFIX) + "auth/pin", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::pinLogin, std::string(PREFIX) + "auth/pin/login", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::account, std::string(PREFIX) + "account", Get, Options);
    ADD_METHOD_TO(MagmaPortalController::agentLogin, std::string(PREFIX) + "agents/login", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::agentPinResetRequest, std::string(PREFIX) + "agents/pin/reset/request", Post, Options);
    ADD_METHOD_TO(MagmaPortalController::agentPinReset, std::string(PREFIX) + "agents/pin/reset", Post, Options);
    METHOD_LIST_END

    Task<HttpResponsePtr> bootstrap(HttpRequestPtr req);
    Task<HttpResponsePtr> plans(HttpRequestPtr req);
    Task<HttpResponsePtr> zoneStatus(HttpRequestPtr req);
    Task<HttpResponsePtr> checkoutGuest(HttpRequestPtr req);
    Task<HttpResponsePtr> checkoutUssd(HttpRequestPtr req);
    Task<HttpResponsePtr> checkoutAuth(HttpRequestPtr req);
    Task<HttpResponsePtr> checkoutStatus(HttpRequestPtr req, std::string intentId);
    Task<HttpResponsePtr> login(HttpRequestPtr req, std::string intentId);
    Task<HttpResponsePtr> redeemVoucher(HttpRequestPtr req);
    Task<HttpResponsePtr> createTicket(HttpRequestPtr req);
    Task<HttpResponsePtr> accountPasswordRequest(HttpRequestPtr req);
    Task<HttpResponsePtr> accountPasswordSet(HttpRequestPtr req);
    Task<HttpResponsePtr> accountLogin(HttpRequestPtr req);
    Task<HttpResponsePtr> pinRequest(HttpRequestPtr req);
    Task<HttpResponsePtr> pinSet(HttpRequestPtr req);
    Task<HttpResponsePtr> pinLogin(HttpRequestPtr req);
    Task<HttpResponsePtr> account(HttpRequestPtr req);
    Task<HttpResponsePtr> agentLogin(HttpRequestPtr req);
    Task<HttpResponsePtr> agentPinResetRequest(HttpRequestPtr req);
    Task<HttpResponsePtr> agentPinReset(HttpRequestPtr req);
};

#endif //DATASUPPORTAPI_MAGMAPORTALCONTROLLER_H
