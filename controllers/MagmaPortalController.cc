//
// MagmaNet — public captive-portal API.
//

#include "MagmaPortalController.h"

#include "MagmaControllerSupport.h"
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

    /** Tenant for the account endpoints: `?business=<id>` or the body field. */
    std::string businessOf(const HttpRequestPtr &req, const Json::Value *json = nullptr) {
        std::string business = queryValue(req, "business");
        if (business.empty() && json != nullptr) {
            business = data_support::utils::jsonString(*json, "business");
        }
        return business;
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
    auto result = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::plans(HttpRequestPtr req) {
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    data_support::dto::BaseApiResponse response;
    response.success = true;
    response.message = "Plans";
    response.result = bootstrap.result["plans"];
    co_return toResponse(response);
}

Task<HttpResponsePtr> MagmaPortalController::zoneStatus(HttpRequestPtr req) {
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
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
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(*json);
    // The guest flow is unauthenticated: no identity may be injected via JSON.
    // The subscriber is found-or-created from `msisdn` in the service.
    dto.subscriberId.clear();
    auto result = co_await magmaService().billing().createCheckoutIntent(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutAuth(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    // MagmaSubscriberJwtAuthFilter has already verified the token and placed
    // the claims on the request. Subscriber id, name, email and msisdn are
    // resolved server-side; anything identity-shaped in the body is ignored.
    const std::string subscriberId = req->attributes()->get<std::string>("subscriberId");
    if (subscriberId.empty()) {
        co_return toResponse(data_support::utils::errorResponse("Subscriber session required"),
                             k401Unauthorized);
    }
    auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(*json);
    dto.subscriberId = subscriberId;
    dto.msisdn = req->attributes()->get<std::string>("msisdn");
    dto.email = req->attributes()->get<std::string>("email");
    dto.customerName = req->attributes()->get<std::string>("fullName");
    auto result = co_await magmaService().billing().createCheckoutIntent(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::checkoutStatus(HttpRequestPtr req, std::string intentId) {
    auto result = co_await magmaService().billing().getCheckoutStatus(intentId);
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::login(HttpRequestPtr req, std::string intentId) {
    auto result = co_await magmaService().billing().loginClient(intentId);
    co_return toResponse(result, result.success ? k200OK : k409Conflict);
}

Task<HttpResponsePtr> MagmaPortalController::redeemVoucher(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto dto = data_support::dto::magma_net::VoucherRedeemDto::fromJson(*json);
    auto result = co_await magmaService().vouchers().redeemVoucher(dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::createTicket(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), "");
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    auto body = *json;
    body["category"] = body.get("category", "CONNECTIVITY").asString();
    body["authorType"] = "CUSTOMER";
    auto result = co_await magmaService().ops().createTicket(
        bootstrap.result["business"]["id"].asString(), body);
    co_return toResponse(result, result.success ? k201Created : k400BadRequest);
}

// ---------------------------------------------------------------- accounts ---
Task<HttpResponsePtr> MagmaPortalController::accountPasswordRequest(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().requestPasswordOtp(
        businessOf(req, json.get()), data_support::utils::jsonString(*json, "msisdn"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::accountPasswordSet(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().setPassword(
        businessOf(req, json.get()), data_support::utils::jsonString(*json, "msisdn"),
        data_support::utils::jsonString(*json, "otp"),
        data_support::utils::jsonString(*json, "password"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::accountLogin(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().login(businessOf(req, json.get()), *json);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

// ---------------------------------------------------------------- PIN ------
Task<HttpResponsePtr> MagmaPortalController::pinRequest(HttpRequestPtr req) {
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
        businessOf(req, json.get()), identifier);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::pinSet(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    const auto identifier = data_support::utils::jsonString(
        *json, "msisdn", data_support::utils::jsonString(*json, "username"));
    auto result = co_await magmaService().accounts().setPin(
        businessOf(req, json.get()), identifier,
        data_support::utils::jsonString(*json, "otp"),
        data_support::utils::jsonString(*json, "pin"));
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}

Task<HttpResponsePtr> MagmaPortalController::pinLogin(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto result = co_await magmaService().accounts().loginWithPin(businessOf(req, json.get()), *json);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

Task<HttpResponsePtr> MagmaPortalController::account(HttpRequestPtr req) {
    const std::string token = bearerToken(req);
    if (token.empty()) {
        co_return toResponse(data_support::utils::errorResponse("Bearer token required"),
                             k401Unauthorized);
    }
    // Subscriber JWT from the PIN sign-in (HS256, JwtBearer config) first,
    // then the legacy HMAC token issued by the password flows.
    const auto jwt = data_support::utils::JwtUtils::verifySubscriberToken(token);
    if (jwt.valid && jwt.role == "SUBSCRIBER") {
        if (jwt.claims.businessId.empty()) {
            co_return toResponse(data_support::utils::errorResponse("Invalid or expired token"),
                                 k401Unauthorized);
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
    auto result = co_await magmaService().accounts().getAccount(payload.businessId, payload.subjectId);
    co_return toResponse(result, result.success ? k200OK : k404NotFound);
}

Task<HttpResponsePtr> MagmaPortalController::agentLogin(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    data_support::dto::magma_net::AgentAuthDto dto(*json);
    auto result = co_await magmaService().agents().agentLogin(
        bootstrap.result["business"]["id"].asString(), dto);
    co_return toResponse(result, result.success ? k200OK : k401Unauthorized);
}

Task<HttpResponsePtr> MagmaPortalController::agentPinResetRequest(HttpRequestPtr req) {
    const auto json = bodyJson(req);
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    auto result = co_await magmaService().agents().requestAgentPinReset(
        bootstrap.result["business"]["id"].asString(),
        json.get("agentIdentifier", "").asString());
    co_return toResponse(result);
}

Task<HttpResponsePtr> MagmaPortalController::agentPinReset(HttpRequestPtr req) {
    const auto json = req->getJsonObject();
    if (!json) {
        co_return jsonGuard();
    }
    auto bootstrap = co_await magmaService().getPortalBootstrap(zoneCodeOf(req), queryValue(req, "business"));
    if (!bootstrap.success) {
        co_return toResponse(bootstrap, k404NotFound);
    }
    auto dto = data_support::dto::magma_net::AgentPinResetDto::fromJson(*json);
    auto result = co_await magmaService().agents().resetAgentPin(
        bootstrap.result["business"]["id"].asString(), dto);
    co_return toResponse(result, result.success ? k200OK : k400BadRequest);
}
