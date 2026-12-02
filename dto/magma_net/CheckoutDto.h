//
// MagmaNet — captive portal DTOs.
//

#ifndef DATASUPPORTAPI_MAGMANETCHECKOUTDTO_H
#define DATASUPPORTAPI_MAGMANETCHECKOUTDTO_H

#include <json/json.h>
#include <string>

namespace data_support::dto::magma_net {

    /**
     * Create-checkout payload. The plan and zone are referenced by their row
     * ids (`planId` / `zoneId`); the backend resolves them and derives the
     * `planCode` / `zoneCode` values used internally (payment descriptions,
     * logging, the sandbox fast-path response).
     *
     * `subscriberId` and `businessId` are never read from the JSON body: the
     * authenticated checkout sets `subscriberId` from the verified JWT (see
     * MagmaSubscriberJwtAuthFilter) and both are scoped to the business the
     * calling `ClientId`/`ClientSecret` resolve to (see authenticateAdmin —
     * resolving the tenant is the backend's sole responsibility). The
     * trouble-free path is a zone that belongs to that business.
     */
    /** Numeric/boolean JSON values must not reach .asString() (it throws). */
    inline std::string jsonScalar(const Json::Value &json, const char *key) {
        if (!json.isObject() || !json.isMember(key) || json[key].isNull()) {
            return "";
        }
        if (json[key].isString()) {
            return json[key].asString();
        }
        if (json[key].isNumeric()) {
            return std::to_string(static_cast<long long>(json[key].asDouble()));
        }
        return "";
    }

    struct CheckoutIntentDto {
        std::string zoneId, planId, mac, ip, msisdn;
        std::string paymentMethod = "MOMO_MTN";
        std::string email, customerName;
        std::string subscriberId;
        // Server-set only: the business the calling ClientId/ClientSecret
        // resolve to. Checkout is refused without one.
        std::string businessId;

        static CheckoutIntentDto fromJson(const Json::Value &json) {
            CheckoutIntentDto dto;
            dto.zoneId = jsonScalar(json, "zoneId");
            dto.planId = jsonScalar(json, "planId");
            dto.mac = jsonScalar(json, "mac");
            dto.ip = jsonScalar(json, "ip");
            dto.msisdn = jsonScalar(json, "msisdn");
            const std::string method = jsonScalar(json, "paymentMethod");
            dto.paymentMethod = method.empty() ? "MOMO_MTN" : method;
            dto.email = jsonScalar(json, "email");
            dto.customerName = jsonScalar(json, "customerName");
            return dto;
        }
    };

    struct VoucherRedeemDto {
        std::string code, zoneCode, mac, ip, msisdn;
        // Server-set only: the business the calling ClientId/ClientSecret
        // resolve to. Redemption is refused without one.
        std::string businessId;

        static VoucherRedeemDto fromJson(const Json::Value &json) {
            VoucherRedeemDto dto;
            dto.code = jsonScalar(json, "code");
            dto.zoneCode = jsonScalar(json, "zoneCode");
            dto.mac = jsonScalar(json, "mac");
            dto.ip = jsonScalar(json, "ip");
            dto.msisdn = jsonScalar(json, "msisdn");
            return dto;
        }
    };

    struct OtpRequestDto {
        std::string msisdn, zoneCode, purpose = "LOGIN";
    };

    struct OtpVerifyDto {
        std::string msisdn, code, purpose = "LOGIN";
    };

} // namespace data_support::dto::magma_net

#endif //DATASUPPORTAPI_MAGMANETCHECKOUTDTO_H
