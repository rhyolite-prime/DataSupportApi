//
// MagmaNet — shared helpers for the MagmaNet HTTP controllers.
//

#ifndef DATASUPPORTAPI_MAGMACONTROLLERSUPPORT_H
#define DATASUPPORTAPI_MAGMACONTROLLERSUPPORT_H

#include <drogon/drogon.h>
#include <json/json.h>

#include <string>

#include "dto/BaseApiResponse.h"
#include "plugins/DataSupportServicePlugin.h"
#include "utils/DbUtils.h"
#include "utils/JsonUtils.h"
#include "utils/PathUtils.h"

namespace data_support::magma {

    struct AdminAuth {
        bool ok = false;
        std::string businessId;
        drogon::HttpResponsePtr error;
    };

    /**
     * Drogon compiles a "{1}" route parameter into ([^/]*) -- zero or more
     * characters (HttpControllersRouter.cc) -- so a request such as
     * GET /admin/subscriptions/ matches subscriptions/{1} with an empty id.
     * Every routing parameter on an admin/operations route is either a UUID or
     * a BIGSERIAL number, so anything else is a client asking for a resource
     * that cannot exist: answer 404 instead of handing the value to PostgreSQL,
     * which would fail the uuid cast and log an ERROR.
     */
    inline bool routableIdParams(const drogon::HttpRequestPtr &req) {
        for (const auto &param : req->getRoutingParameters()) {
            if (!utils::isUuid(param) && !utils::isDigits(param)) {
                return false;
            }
        }
        return true;
    }

    /** ClientId/ClientSecret authentication, matching ThirdPartyController. */
    inline drogon::Task<AdminAuth> authenticateAdmin(drogon::HttpRequestPtr req) {
        AdminAuth auth;
        const auto clientId = req->getHeader("ClientId");
        const auto clientSecret = req->getHeader("ClientSecret");
        if (clientId.empty() || clientSecret.empty()) {
            auth.error = drogon::HttpResponse::newHttpJsonResponse(
                utils::errorResponse("ClientId and ClientSecret headers are required").toJson());
            auth.error->setStatusCode(drogon::k400BadRequest);
            co_return auth;
        }

        auto plugin = drogon::app().getPlugin<data_support::plugins::DataSupportServicePlugin>();
        if (!plugin) {
            auth.error = drogon::HttpResponse::newHttpJsonResponse(
                utils::errorResponse("Service plugin is not running").toJson());
            auth.error->setStatusCode(drogon::k500InternalServerError);
            co_return auth;
        }
        auto identity = co_await plugin->getBusinessApiKeyService()
                            .validateApiCredentials(clientId, clientSecret);
        if (!identity.isValid) {
            auth.error = drogon::HttpResponse::newHttpJsonResponse(
                utils::errorResponse(identity.errorMessage.empty() ? "Invalid API credentials"
                                                                   : identity.errorMessage).toJson());
            auth.error->setStatusCode(drogon::k401Unauthorized);
            co_return auth;
        }

        if (!routableIdParams(req)) {
            auth.error = drogon::HttpResponse::newHttpJsonResponse(
                utils::errorResponse("Not found").toJson());
            auth.error->setStatusCode(drogon::k404NotFound);
            co_return auth;
        }

        auth.ok = true;
        auth.businessId = identity.businessId;
        co_return auth;
    }

    /**
     * Every Magma endpoint answers in camelCase. Database columns and the
     * hand-built keys inside the services stay snake_case -- do not rename them,
     * they are also read back as row keys -- and the translation happens here,
     * once, on the way out so no endpoint can forget it.
     */
    inline drogon::HttpResponsePtr toResponse(const dto::BaseApiResponse &response,
                                              drogon::HttpStatusCode status = drogon::k200OK) {
        Json::Value payload = response.toJson();
        payload["result"] = utils::JsonUtils::convertKeysToCamelCaseDeep(response.result);
        auto resp = drogon::HttpResponse::newHttpJsonResponse(payload);
        resp->setStatusCode(status);
        return resp;
    }

    /**
     * Drogon ships `template <typename T> HttpResponsePtr toResponse(T &&)` as a
     * stub that logs "You must specialize the toResponse template…" and calls
     * exit(1). Its forwarding reference beats the const-lvalue-reference overload
     * above for every one-argument call:
     *
     *   - a non-const lvalue binds `BaseApiResponse&` exactly, while ours needs a
     *     const qualification;
     *   - a temporary binds an rvalue reference, which outranks an lvalue
     *     reference binding ([over.ics.rank]/3.2.3).
     *
     * The observable symptom was /admin/overview logging the stub message and
     * the process exiting. Two-argument calls were never affected (arity), which
     * is why only some endpoints died.
     *
     * These two overloads make the non-template win for lvalues and temporaries
     * alike. Do not "simplify" them into one overload taking by value — drogon's
     * template would take over again.
     */
    inline drogon::HttpResponsePtr toResponse(dto::BaseApiResponse &response,
                                              drogon::HttpStatusCode status = drogon::k200OK) {
        return toResponse(static_cast<const dto::BaseApiResponse &>(response), status);
    }

    inline drogon::HttpResponsePtr toResponse(dto::BaseApiResponse &&response,
                                              drogon::HttpStatusCode status = drogon::k200OK) {
        return toResponse(static_cast<const dto::BaseApiResponse &>(response), status);
    }

    inline drogon::HttpResponsePtr jsonGuard() {
        return toResponse(utils::errorResponse("Invalid JSON body"), drogon::k400BadRequest);
    }

    inline Json::Value bodyJson(const drogon::HttpRequestPtr &req) {
        const auto json = req->getJsonObject();
        return json ? *json : Json::Value(Json::objectValue);
    }

    inline std::string queryValue(const drogon::HttpRequestPtr &req, const std::string &name,
                                  const std::string &fallback = "") {
        const std::string value = req->getParameter(name);
        return value.empty() ? fallback : value;
    }

    inline int queryInt(const drogon::HttpRequestPtr &req, const std::string &name, int fallback) {
        const std::string value = req->getParameter(name);
        if (value.empty()) {
            return fallback;
        }
        try {
            return std::stoi(value);
        } catch (...) {
            return fallback;
        }
    }

} // namespace data_support::magma

#endif //DATASUPPORTAPI_MAGMACONTROLLERSUPPORT_H
