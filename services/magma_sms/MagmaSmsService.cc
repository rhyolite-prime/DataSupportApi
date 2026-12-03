//
// MagmaNet — transactional SMS.
//

#include "MagmaSmsService.h"

#include <iomanip>
#include <sstream>

#include "services/magma_net/MagmaSettings.h"
#include "services/magma_net/MagmaSupport.h"
#include "utils/PhoneNumberFormatter.h"
#include "utils/UrlUtils.h"

using namespace drogon;
using namespace data_support::utils;

namespace data_support::services {

    namespace {
        constexpr const char *kDefaultRhyoliteSmsBaseUrl = "https://sms-api.rhyoliteprime.com";
        constexpr const char *kRhyoliteSmsMessagesPath = "/api/v1/messages";
        constexpr int kDefaultSimSlot = 1;
        constexpr int kDefaultTtlSeconds = 3600;

        std::string stripTrailingSlash(std::string value) {
            while (value.size() > 1 && value.back() == '/') {
                value.pop_back();
            }
            return value;
        }

        std::string resolveBearerToken(const Json::Value &sms) {
            for (const char *key : {"ApiKey", "BearerToken", "Token", "AccessToken"}) {
                const std::string value = trimCopy(jsonString(sms, key));
                if (!value.empty()) {
                    if (lowerCopy(value).starts_with("bearer ")) {
                        return trimCopy(value.substr(7));
                    }
                    return value;
                }
            }
            return "";
        }

        std::string resolveDeviceId(const Json::Value &sms) {
            for (const char *key : {"DeviceId", "device_id", "deviceId"}) {
                const std::string value = trimCopy(jsonString(sms, key));
                if (!value.empty()) {
                    return value;
                }
            }
            return "";
        }

        int resolveIntOption(const Json::Value &sms,
                             std::initializer_list<const char *> keys,
                             int fallback) {
            for (const char *key : keys) {
                if (sms.isObject() && sms.isMember(key) && !sms[key].isNull()) {
                    const int value = static_cast<int>(jsonInt64(sms, key, fallback));
                    if (value > 0) {
                        return value;
                    }
                }
            }
            return fallback;
        }
    }

    Task<bool> MagmaSmsService::send(const std::string &businessId,
                                     const std::string &msisdn,
                                     const std::string &message) {
        if (msisdn.empty() || message.empty()) {
            co_return false;
        }

        if (MagmaSettings::instance().sandboxPayments) {
            LOG_INFO << "[MagmaSms][sandbox] to=" << msisdn << " body=" << message;
            co_return true;
        }

        try {
            auto config = co_await magma::businessConfig(businessId);
            const auto &sms = config["HubtelSmsApi"];
            if (sms.isNull()) {
                LOG_WARN << "[MagmaSms] HubtelSmsApi is not configured for business " << businessId;
                co_return false;
            }
            const std::string clientId = sms.get("ClientId", sms.get("ApiIdOrUsername", "")).asString();
            const std::string clientSecret =
                sms.get("ClientSecret", sms.get("ApiKeyOrPassword", "")).asString();
            const std::string senderId = sms.get("SenderId", "MagmaNet").asString();
            if (clientId.empty() || clientSecret.empty() || senderId.empty()) {
                co_return false;
            }

            auto client = HttpClient::newHttpClient("https://sms.hubtel.com");
            auto req = HttpRequest::newHttpRequest();
            req->setMethod(Get);
            req->setPath("/v1/messages/send");
            req->setParameter("clientsecret", clientSecret);
            req->setParameter("clientid", clientId);
            req->setParameter("from", senderId);
            req->setParameter("to", msisdn);
            req->setParameter("content", message);

            auto response = co_await client->sendRequestCoro(req, 15.0);
            if (response == nullptr) {
                co_return false;
            }
            if (response->getStatusCode() != k201Created &&
                response->getStatusCode() != k200OK) {
                LOG_WARN << "[MagmaSms] send failed: " << response->getStatusCode()
                         << " " << std::string(response->getBody());
                co_return false;
            }
            co_return true;
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaSms] send error: " << e.what();
            co_return false;
        }
    }

    Task<bool> MagmaSmsService::sendViaRhyoliteGateway(const std::string &businessId,
                                                       const std::string &msisdn,
                                                       const std::string &message) {
        co_return co_await sendViaRhyoliteGateway(businessId, msisdn, message, "", 0, 0);
    }

    Task<bool> MagmaSmsService::sendViaRhyoliteGateway(const std::string &businessId,
                                                       const std::string &msisdn,
                                                       const std::string &message,
                                                       const std::string &deviceIdOverride,
                                                       int simSlotOverride,
                                                       int ttlOverride) {
        const std::string formattedRecipient = PhoneNumberFormatter::formatPhoneNumber(trimCopy(msisdn));
        if (formattedRecipient.empty() || message.empty()) {
            co_return false;
        }

        if (MagmaSettings::instance().sandboxPayments) {
            LOG_INFO << "[MagmaSms][sandbox][rhyolite] to=" << formattedRecipient
                     << " body=" << message;
            co_return true;
        }

        try {
            auto config = co_await magma::businessConfig(businessId);
            const auto &sms = config["RhyoliteSmsApi"];
            if (sms.isNull() || !sms.isObject()) {
                LOG_WARN << "[MagmaSms] RhyoliteSmsApi is not configured for business " << businessId;
                co_return false;
            }

            const std::string token = resolveBearerToken(sms);
            const std::string deviceId = !trimCopy(deviceIdOverride).empty()
                                             ? trimCopy(deviceIdOverride)
                                             : resolveDeviceId(sms);
            if (token.empty() || deviceId.empty()) {
                LOG_WARN << "[MagmaSms] RhyoliteSmsApi credentials or device_id incomplete for business "
                         << businessId;
                co_return false;
            }

            const int simSlot = simSlotOverride > 0
                                    ? simSlotOverride
                                    : resolveIntOption(sms, {"SimSlot", "sim_slot", "simSlot"},
                                                       kDefaultSimSlot);
            const int ttl = ttlOverride > 0
                                ? ttlOverride
                                : resolveIntOption(sms, {"Ttl", "ttl"}, kDefaultTtlSeconds);

            std::string rawBaseUrl = trimCopy(jsonString(sms, "BaseUrl"));
            if (rawBaseUrl.empty()) {
                rawBaseUrl = kDefaultRhyoliteSmsBaseUrl;
            }
            const auto parsedUrl = UrlUtils::parseUrl(stripTrailingSlash(rawBaseUrl));
            const std::string basePath = stripTrailingSlash(parsedUrl.path);
            std::string requestPath = kRhyoliteSmsMessagesPath;
            if (!basePath.empty() && basePath != "/") {
                requestPath = basePath.ends_with(kRhyoliteSmsMessagesPath)
                                  ? basePath
                                  : basePath + kRhyoliteSmsMessagesPath;
            }

            Json::Value payload(Json::objectValue);
            payload["to"] = formattedRecipient;
            payload["message"] = message;
            payload["device_id"] = deviceId;
            payload["sim_slot"] = simSlot;
            payload["ttl"] = ttl;

            auto client = HttpClient::newHttpClient(parsedUrl.host);
            auto req = HttpRequest::newHttpRequest();
            req->setMethod(Post);
            req->setPath(requestPath);
            req->setContentTypeCode(CT_APPLICATION_JSON);
            req->addHeader("Authorization", "Bearer " + token);
            req->setBody(toJsonString(payload));

            auto response = co_await client->sendRequestCoro(req, 15.0);
            if (response == nullptr) {
                LOG_WARN << "[MagmaSms] Rhyolite SMS send failed: no response";
                co_return false;
            }

            const auto statusCode = response->getStatusCode();
            if (statusCode != k200OK && statusCode != k201Created && statusCode != k202Accepted) {
                LOG_WARN << "[MagmaSms] Rhyolite SMS send failed: " << statusCode
                         << " " << std::string(response->getBody());
                co_return false;
            }
            co_return true;
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaSms] Rhyolite SMS send error: " << e.what();
            co_return false;
        }
    }

    Task<bool> MagmaSmsService::sendReceipt(const std::string &businessId,
                                            const std::string &msisdn,
                                            const std::string &planName,
                                            const std::string &allowance,
                                            double amount,
                                            const std::string &reference) {
        std::ostringstream message;
        message << "MagmaNet: " << planName << " (" << allowance << ") activated. GHS "
                << std::fixed << std::setprecision(2) << amount
                << ". Ref " << reference << ". Dial the portal for help.";
        co_return co_await send(businessId, msisdn, message.str());
    }

    Task<bool> MagmaSmsService::sendOtp(const std::string &businessId,
                                        const std::string &msisdn,
                                        const std::string &code) {
        const std::string message = "MagmaNet: your verification code is " + code +
                                    ". It expires in 5 minutes. Never share it.";
        co_return co_await send(businessId, msisdn, message);
    }

    Task<bool> MagmaSmsService::sendOutageNotice(const std::string &businessId,
                                                 const std::string &msisdn,
                                                 const std::string &zoneName) {
        const std::string message = "MagmaNet: we are aware of a service disruption at " +
                                    zoneName + ". Our team is working on it.";
        co_return co_await send(businessId, msisdn, message);
    }

} // namespace data_support::services
