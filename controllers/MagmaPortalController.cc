//
// MagmaNet — captive-portal API.
//
// Every endpoint here requires the business `ClientId`/`ClientSecret` headers
// (see authenticateAdmin): the tenant is resolved from those credentials and
// never from the request — `?business=` and body `business` fields are
// ignored on purpose, so a caller cannot impersonate another tenant. The
// portal page and every other caller must present the credential pair
// issued for the business whose KPIs/plans they want to serve.
//
// `checkout/auth` and `account` additionally need a subscriber Bearer token
// (HS256 JWT from the PIN flows, or the legacy HMAC token for GET /account);
// that identity must belong to the business the credentials resolve to.
//
// `checkout/ussd` is the machine-facing flavour for the USSD platform: the
// same credentials, hosted by the USSD service server-side. It pushes the
// MoMo prompt to the payer's phone and returns the message the USSD menu
// reads out. Both checkout channels accept `beneficiaryMsisdn` to buy a plan
// for someone else (see CheckoutDto).
//

#include "MagmaPortalController.h"

#include "MagmaControllerSupport.h"
#include "constants/ErrorCode.h"
#include "dto/magma_net/AgentDto.h"
#include "dto/magma_net/CheckoutDto.h"
#include "plugins/DataSupportServicePlugin.h"
#include "services/magma_net/MagmaSettings.h"
#include "utils/HmacUtils.h"
#include "utils/JwtUtils.h"

using namespace drogon;
using namespace data_support::magma;

namespace {
    data_support::services::MagmaNetService &magmaService() {
        return app().getPlugin<data_support::plugins::DataSupportServicePlugin>()->getMagmaNetService();
    }

    std::string zoneCodeOf(const HttpRequestPtr &req) {
        return queryValue(req, "zone");
    }

    std::string bearerToken(const HttpRequestPtr &req) {
        const std::string header = req->getHeader("authorization");
        const std::string prefix = "bearer ";
        if (header.size() <= prefix.size() ||
            data_support::utils::lowerCopy(header.substr(0, prefix.size())) != prefix) {
            return "";
        }
        return data_support::utils::trimCopy(header.substr(prefix.size()));
    }
}

Task<HttpResponsePtr> MagmaPortalController::bootstrap(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    auto result = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), auth.businessId);
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::plans(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    // The portal's buying screen lists only enabled, published plans, in the
    // slim shape it renders: {id, name, planCode, planType, price}. The tenant
    // comes from the credentials (never from the query), `zone` optionally
    // narrows the list to one zone's scope, and `planType` filters by type.
    auto result = co_await magmaService().plans().listActivePortalPlans(
        auth.businessId,
        zoneCodeOf(req),
        queryValue(req, "planType"));
    if (!result.success) {
        const int code = result.error.isMember("code") ? result.error["code"].asInt() : 0;
        co_return toResponse(result, code == data_support::constants::ERR_RESOURCE_NOT_FOUND
                                         ? k404NotFound
                                         : k400BadRequest);
    }
    co_return toResponse(result);
}

Task<HttpResponsePtr> MagmaPortalController::zoneStatus(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), auth.businessId);
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    data_support::dto::BaseApiResponse response;
    response.success = true;
    response.message = "Zone status";
    response.result["zone"] = bootstrap.result["zone"];
    co_return toResponse(response);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutGuest(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(*json);
    // Identity may not be injected via JSON: the subscriber is found-or-created
    // from `msisdn`, the tenant from the caller's credentials.
    dto.subscriberId.clear();
    dto.businessId = auth.businessId;
    dto.source = "WEB";
    auto result = co_await magmaService().billing().createCheckoutIntent(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutUssd(HttpRequestPtr req) {
    // The USSD platform is a server-side caller: it authenticates with the
    // business's ClientId/ClientSecret like every other server. The buyer is
    // the phone number on the MoMo prompt; identity is never taken from the
    // body. `mac` is absent — the caller is on a phone session. `zoneId` may
    // be empty (shared shortcode): the tenant's oldest LIVE zone is billed.
    // `provider` is the network the code was dialed on (mtn | vodafone |
    // telecel | airtel) and is mapped to Hubtel's MoMo channel. The plan may
    // be bought for someone else by passing `beneficiaryMsisdn`.
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(*json);
    dto.subscriberId.clear();
    dto.businessId = auth.businessId;
    dto.source = "USSD";
    auto result = co_await magmaService().billing().createCheckoutIntent(dto);
    // The USSD menu reads this message out to the caller, so surface the
    // Hubtel prompt at the top level of the envelope as well.
    if (result.success && result.result.isObject() && result.result.isMember("message")) {
        result.message = result.result["message"].asString();
    }
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutAuth(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    // MagmaSubscriberJwtAuthFilter has already verified the token and placed
    // the claims on the request. Subscriber id, name, email and msisdn are
    // resolved server-side; anything identity-shaped in the body is ignored.
    const std::string subscriberId = req->attributes()->get<std::string>("subscriberId");
    const std::string tokenBusiness = req->attributes()->get<std::string>("businessId");
    if (subscriberId.empty() || tokenBusiness.empty() ||
        tokenBusiness != auth.businessId) {
        // The token was issued for a different tenant than the one the
        // credentials resolve to (or carries no usable session at all).
        co_return toResponse(data_support::utils::errorResponse(
                                 "Subscriber session is not valid for this business"),
                             k403Forbidden);
    }
    auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(*json);
    dto.businessId = auth.businessId;
    dto.source = "WEB";
    dto.subscriberId = subscriberId;
    dto.msisdn = req->attributes()->get<std::string>("msisdn");
    dto.email = req->attributes()->get<std::string>("email");
    dto.customerName = req->attributes()->get<std::string>("fullName");
    auto result = co_await magmaService().billing().createCheckoutIntent(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutStatus(HttpRequestPtr req, std::string intentId) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    auto result = co_await magmaService().billing().getCheckoutStatus(intentId, auth.businessId);
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::login(HttpRequestPtr req, std::string intentId) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    auto result = co_await magmaService().billing().loginClient(intentId, auth.businessId);
    co_return toResponse(result, result.success ? k200OK : k409Conflict);
}

Task<HttpResponsePtr> MagmaPortalController::redeemVoucher(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::VoucherRedeemDto::fromJson(*json);
    dto.businessId = auth.businessId;
    auto result = co_await magmaService().vouchers().redeemVoucher(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::createTicket(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto body = *json;
    body["category"] = body.get("category", "CONNECTIVITY").asString();
    body["authorType"] = "CUSTOMER";
    auto result = co_await magmaService().ops().createTicket(auth.businessId, body);
    co_return toResponse(result, result.success ? k201Created : k400BadRequest);
}

// ---------------------------------------------------------------- accounts ---
Task<HttpResponsePtr> MagmaPortalController::accountPasswordRequest(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().requestPasswordOtp(
        auth.businessId, data_support::utils::jsonString(*json, "msisdn"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::accountPasswordSet(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().setPassword(
        auth.businessId, data_support::utils::jsonString(*json, "msisdn"),
        data_support::utils::jsonString(*json, "otp"),
        data_support::utils::jsonString(*json, "password"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::accountLogin(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().login(auth.businessId, *json);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

// ---------------------------------------------------------------- PIN ------
Task<HttpResponsePtr> MagmaPortalController::pinRequest(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    // Same SMS one-time code the password flow uses. Password and PIN share the
    // single otp_hash slot on the subscriber row — the newest request is the
    // code that will verify, and it proves possession of the phone; possession
    // authorises choosing either credential. Restricting codes by purpose would
    // need a purpose column (deliberate follow-up, not a silent side effect).
    const auto identifier = data_support::utils::jsonString(
        *json, "msisdn", data_support::utils::jsonString(*json, "username"));
    auto result = co_await magmaService().accounts().requestPasswordOtp(
        auth.businessId, identifier);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::pinSet(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    const auto identifier = data_support::utils::jsonString(
        *json, "msisdn", data_support::utils::jsonString(*json, "username"));
    auto result = co_await magmaService().accounts().setPin(
        auth.businessId, identifier,
        data_support::utils::jsonString(*json, "otp"),
        data_support::utils::jsonString(*json, "pin"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::pinLogin(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().loginWithPin(auth.businessId, *json);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

Task<HttpResponsePtr> MagmaPortalController::account(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const std::string token = bearerToken(req);
    if (token.empty()) {
        co_return toResponse(data_support::utils::errorResponse("Bearer token required"),
                             k401Unauthorized);
    }
    // Subscriber JWT from the PIN sign-in (HS256, JwtBearer config) first,
    // then the legacy HMAC token issued by the password flows. Either identity
    // must belong to the business the credentials resolve to.
    const auto jwt = data_support::utils::JwtUtils::verifySubscriberToken(token);
    if (jwt.valid && jwt.role == "SUBSCRIBER") {
        if (jwt.claims.businessId.empty() || jwt.claims.businessId != auth.businessId) {
            co_return toResponse(data_support::utils::errorResponse(
                                     "Subscriber session is not valid for this business"),
                                 k403Forbidden);
        }
        auto result = co_await magmaService().accounts().getAccount(jwt.claims.businessId,
                                                                    jwt.claims.subscriberId);
        co_return toResponse(result, result.success ? k200OK : k404NotFound);
    }
    const auto payload = data_support::utils::HmacUtils::verifyToken(
        data_support::services::MagmaSettings::instance().hmacKey, token);
    if (!payload.valid || payload.role != "SUBSCRIBER") {
        co_return toResponse(data_support::utils::errorResponse("Invalid or expired token"),
                             k401Unauthorized);
    }
    if (payload.businessId != auth.businessId) {
        co_return toResponse(data_support::utils::errorResponse(
                                 "Subscriber session is not valid for this business"),
                             k403Forbidden);
    }
    auto result = co_await magmaService().accounts().getAccount(payload.businessId, payload.subjectId);
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::agentLogin(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    data_support::dto::magma_net::AgentAuthDto dto(*json);
    auto result = co_await magmaService().agents().agentLogin(auth.businessId, dto);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

Task<HttpResponsePtr> MagmaPortalController::agentPinResetRequest(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = bodyJson(req);
    auto result = co_await magmaService().agents().requestAgentPinReset(
        auth.businessId,
        json.get("agentIdentifier", "").asString());
    co_return toResponse(result);
}

Task<HttpResponsePtr> MagmaPortalController::agentPinReset(HttpRequestPtr req) {
    const auto auth = co_await authenticateAdmin(req);
    if (!auth.ok) {
        co_return auth.error;
    }
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::AgentPinResetDto::fromJson(*json);
    auto result = co_await magmaService().agents().resetAgentPin(auth.businessId, dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}
