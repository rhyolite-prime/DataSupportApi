//
// MagmaNet — unit tests for the voucher/HMAC primitives.
//
// These deliberately avoid the database: they cover the pieces that are easy
// to break silently (code normalisation, hash stability, token expiry).
//

#include <drogon/drogon_test.h>

#include <sstream>
#include <string>

#include "dto/DirectReceiveMoneyDto.h"
#include "dto/magma_net/CheckoutDto.h"
#include "services/magma_net/MagmaAccountRules.h"
#include "services/magma_net/MagmaPartnerCallbackRules.h"
#include "services/magma_net/MagmaFeeRules.h"
#include "services/magma_net/MagmaPortalPlanRules.h"
#include "utils/HmacUtils.h"
#include "utils/JsonUtils.h"
#include "utils/PathUtils.h"
#include "utils/PhoneNumberFormatter.h"
#include "utils/QueryUtils.h"

using data_support::services::magma::PortalPlanRules;
using data_support::utils::HmacUtils;
using data_support::utils::QueryUtils;

// Drogon decomposes an assertion into `Decomposer() <= expr`, which binds to the
// leftmost comparison and yields a ComparsionResult. That type has no
// `operator&&`, so an assertion like CHECK(a == 1 && b == "x") does not compile:
//
//   error: no match for 'operator&&' (operand types are
//          'drogon::test::internal::ComparsionResult' and 'bool')
//
// Keep every assertion to a single comparison -- compare the whole container, or
// split it in two (using REQUIRE for the first when the second would index into
// it).

DROGON_TEST(MagmaVoucherCodeNormalisation)
{
    CHECK(HmacUtils::normaliseVoucherCode("k7qm-3xzp-9wtd") == "K7QM3XZP9WTD");
    CHECK(HmacUtils::normaliseVoucherCode(" K7QM 3XZP 9WTD ") == "K7QM3XZP9WTD");
    // Crockford aliases: I/L -> 1, O -> 0, U -> V.
    CHECK(HmacUtils::normaliseVoucherCode("ILOU") == "110V");
    CHECK(HmacUtils::normaliseVoucherCode("").empty());
}

DROGON_TEST(MagmaVoucherCodeShape)
{
    const std::string code = HmacUtils::generateVoucherCode(3, 4);
    CHECK(code.size() == 14u);  // 3 groups of 4 plus 2 dashes
    CHECK(code[4] == '-');
    CHECK(code[9] == '-');

    const std::string normalised = HmacUtils::normaliseVoucherCode(code);
    CHECK(normalised.size() == 12u);
    for (char c : normalised) {
        CHECK(std::string("0123456789ABCDEFGHJKMNPQRSTVWXYZ").find(c) != std::string::npos);
    }

    // Two generations must not collide in practice.
    CHECK(HmacUtils::generateVoucherCode() != HmacUtils::generateVoucherCode());
}

DROGON_TEST(MagmaVoucherHashIsStable)
{
    const std::string key = "test-pepper";
    const std::string a = HmacUtils::hmacSha256Hex(key, "K7QM3XZP9WTD");
    const std::string b = HmacUtils::hmacSha256Hex(key, "K7QM3XZP9WTD");
    const std::string c = HmacUtils::hmacSha256Hex("other-pepper", "K7QM3XZP9WTD");

    CHECK(a == b);
    CHECK(a != c);
    CHECK(a.size() == 64u);
    CHECK(HmacUtils::hmacSha256Hex(key, "K7QM3XZP9WTE") != a);
}

DROGON_TEST(MagmaTransactionFeeCalculation)
{
    Json::Value config(Json::objectValue);
    config["HubtelPaymentApi"]["FeesInPercentage"] = 2;

    data_support::services::magma::TransactionFeeSplit split;
    CHECK(data_support::services::magma::calculateTransactionFee(config, 100.0, 85.0, split));
    CHECK(split.percentage == 2.0);
    CHECK(split.fee == 2.0);
    CHECK(split.net == 83.0);

    // Amounts round to pesewas.
    config["HubtelPaymentApi"]["FeesInPercentage"] = 2.5;
    CHECK(data_support::services::magma::calculateTransactionFee(config, 10.01, 8.50, split));
    CHECK(split.fee == 0.25);
    CHECK(split.net == 8.25);

    // Missing configuration is backward-compatible and means no fee.
    Json::Value noFee(Json::objectValue);
    CHECK(data_support::services::magma::calculateTransactionFee(noFee, 10.0, 8.5, split));
    CHECK(split.fee == 0.0);
    CHECK(split.net == 8.5);

    config["HubtelPaymentApi"]["FeesInPercentage"] = 101;
    CHECK(!data_support::services::magma::calculateTransactionFee(config, 10.0, 8.5, split));
}

DROGON_TEST(MagmaSecureEquals)
{
    CHECK(HmacUtils::secureEquals("abc123", "abc123"));
    CHECK(!HmacUtils::secureEquals("abc123", "abc124"));
    CHECK(!HmacUtils::secureEquals("abc", "abcd"));
    CHECK(HmacUtils::secureEquals("", ""));
}

DROGON_TEST(MagmaPortalTokenRoundTrip)
{
    const std::string key = "token-key";
    const std::string token = HmacUtils::signToken(key, "biz-1", "sub-1", "AGENT", 3600);

    const auto payload = HmacUtils::verifyToken(key, token);
    CHECK(payload.valid);
    CHECK(payload.businessId == "biz-1");
    CHECK(payload.subjectId == "sub-1");
    CHECK(payload.role == "AGENT");
    CHECK(payload.expiresAt > HmacUtils::nowEpochSeconds());

    const auto wrongKey = HmacUtils::verifyToken("another-key", token);
    CHECK(!wrongKey.valid);

    // Expired tokens must be rejected even with the right key.
    const std::string expired = HmacUtils::signToken(key, "biz-1", "sub-1", "AGENT", -10);
    CHECK(!HmacUtils::verifyToken(key, expired).valid);

    // Tampering with the payload invalidates the signature.
    std::string tampered = token;
    tampered[0] = tampered[0] == 'A' ? 'B' : 'A';
    CHECK(!HmacUtils::verifyToken(key, tampered).valid);
}

DROGON_TEST(MagmaHexRoundTrip)
{
    const std::string hex = HmacUtils::randomHex(8);
    CHECK(hex.size() == 16u);
    const auto bytes = HmacUtils::fromHex(hex);
    CHECK(bytes.size() == 8u);
    CHECK(HmacUtils::toHex(bytes) == hex);
    CHECK(HmacUtils::fromHex("not-hex").empty());
}

DROGON_TEST(MagmaBase32IsCrockford)
{
    const std::vector<unsigned char> bytes = {0x00, 0x00, 0x00, 0x00, 0x00};
    const std::string encoded = HmacUtils::base32Encode(bytes);
    CHECK(encoded.find('I') == std::string::npos);
    CHECK(encoded.find('L') == std::string::npos);
    CHECK(encoded.find('O') == std::string::npos);
    CHECK(encoded.find('U') == std::string::npos);
}

DROGON_TEST(MagmaPathNormalisation)
{
    using data_support::utils::normaliseRequestPath;

    // A trailing slash must not become an empty route parameter: drogon compiles
    // "{1}" into ([^/]*), so "/subscriptions/" otherwise matches the item route
    // with an empty id ("invalid input syntax for type uuid: """).
    CHECK(normaliseRequestPath("/api/v1/magma/admin/subscriptions/") ==
          "/api/v1/magma/admin/subscriptions");
    CHECK(normaliseRequestPath("/api/v1/magma/admin/subscriptions") ==
          "/api/v1/magma/admin/subscriptions");
    CHECK(normaliseRequestPath("/api/v1/magma/admin/subscriptions//") ==
          "/api/v1/magma/admin/subscriptions");
    CHECK(normaliseRequestPath("//api//v1//zones") == "/api/v1/zones");
    CHECK(normaliseRequestPath("/api/v1/magma/admin/zones/abc/health/") ==
          "/api/v1/magma/admin/zones/abc/health");

    // The root and empty paths keep their meaning.
    CHECK(normaliseRequestPath("/") == "/");
    CHECK(normaliseRequestPath("") == "");
}

DROGON_TEST(MagmaRouteIdPredicates)
{
    using data_support::utils::isDigits;
    using data_support::utils::isUuid;

    CHECK(isUuid("22222222-2222-2222-2222-222222222222"));
    CHECK(isUuid("fc08f356-2e47-d0fb-84b5-6cf23ceba67d"));
    CHECK(!isUuid(""));
    CHECK(!isUuid("abc"));
    CHECK(!isUuid("22222222-2222-2222-2222-22222222222"));    // 35 chars
    CHECK(!isUuid("22222222-2222-2222-2222-2222222222222"));  // 37 chars
    CHECK(!isUuid("2222222x-2222-2222-2222-222222222222"));   // not hex
    CHECK(!isUuid("22222222_2222_2222_2222_222222222222"));   // separators

    // BIGSERIAL route ids (alerts, outbox) are digits, not UUIDs.
    CHECK(isDigits("1"));
    CHECK(isDigits("31976867"));
    CHECK(!isDigits(""));
    CHECK(!isDigits("12a"));
    CHECK(!isDigits("-1"));
}

DROGON_TEST(MagmaResponseKeysAreCamelCase)
{
    using data_support::utils::JsonUtils;

    // A row the way jsonRow() hands it over: column names, string values.
    Json::Value row(Json::objectValue);
    row["zone_code"] = "Z-TEST";
    row["created_at"] = "2026-12-01T00:00:00Z";
    row["status"] = "LIVE";
    row["upstream_down_mbps"] = "25.00";
    Json::Value counts(Json::objectValue);
    counts["active_sessions"] = "3";
    row["counts"] = counts;

    const Json::Value converted = JsonUtils::convertKeysToCamelCaseDeep(row);
    CHECK(converted.isMember("zoneCode"));
    CHECK(!converted.isMember("zone_code"));
    CHECK(converted["zoneCode"].asString() == "Z-TEST");
    CHECK(converted["createdAt"].asString() == "2026-12-01T00:00:00Z");
    CHECK(converted["upstreamDownMbps"].asString() == "25.00");
    CHECK(converted["status"].asString() == "LIVE");          // single word unchanged
    CHECK(converted["counts"]["activeSessions"].asString() == "3");

    // JSON held as *text* (provider callbacks, plan snapshots) keeps its keys.
    Json::Value opaque(Json::objectValue);
    opaque["raw_callback"] = "{\"plan_id\":\"p1\"}";
    const Json::Value opaqueConverted = JsonUtils::convertKeysToCamelCaseDeep(opaque);
    CHECK(opaqueConverted["rawCallback"].asString() == "{\"plan_id\":\"p1\"}");

    // Arrays of rows survive the walk.
    Json::Value rows(Json::arrayValue);
    rows.append(converted);
    CHECK(JsonUtils::convertKeysToCamelCaseDeep(rows).size() == 1u);

    // toCamelCase itself.
    CHECK(JsonUtils::toCamelCase("plan_code") == "planCode");
    CHECK(JsonUtils::toCamelCase("radius_secret_ciphertext") == "radiusSecretCiphertext");
    CHECK(JsonUtils::toCamelCase("id") == "id");
    CHECK(JsonUtils::toCamelCase("_id") == "id");
    CHECK(JsonUtils::toCamelCase("a__b") == "aB");
    CHECK(JsonUtils::toCamelCase("trail_") == "trail");
}

DROGON_TEST(MagmaPlanTypeFilterParsing)
{
    const std::vector<std::string> allowed{"TIME", "VOLUME", "UNLIMITED"};
    std::vector<std::string> values;
    std::string error;

    // Absent or blank means "every plan type", not an error.
    CHECK(QueryUtils::parseCsvEnum("", allowed, values, error, "planType"));
    CHECK(values.empty());
    CHECK(QueryUtils::parseCsvEnum("   ", allowed, values, error, "planType"));
    CHECK(values.empty());
    CHECK(QueryUtils::joinCsv(values).empty());

    // One type, any case, surrounding spaces tolerated.
    CHECK(QueryUtils::parseCsvEnum("VOLUME", allowed, values, error, "planType"));
    CHECK(values == std::vector<std::string>{"VOLUME"});
    CHECK(QueryUtils::parseCsvEnum("unlimited", allowed, values, error, "planType"));
    CHECK(values == std::vector<std::string>{"UNLIMITED"});
    CHECK(QueryUtils::parseCsvEnum(" Volume ", allowed, values, error, "planType"));
    CHECK(values == std::vector<std::string>{"VOLUME"});

    // Several types, deduplicated, order preserved; this is the SQL payload.
    CHECK(QueryUtils::parseCsvEnum("volume, UNLIMITED", allowed, values, error, "planType"));
    CHECK(QueryUtils::joinCsv(values) == "VOLUME,UNLIMITED");
    CHECK(QueryUtils::parseCsvEnum("VOLUME,volume,VOLUME", allowed, values, error, "planType"));
    CHECK(QueryUtils::joinCsv(values) == "VOLUME");
    CHECK(QueryUtils::parseCsvEnum("VOLUME,,UNLIMITED,", allowed, values, error, "planType"));
    CHECK(QueryUtils::joinCsv(values) == "VOLUME,UNLIMITED");

    // Unknown types fail loudly so the endpoint can answer 400.
    CHECK(!QueryUtils::parseCsvEnum("HYBRID", allowed, values, error, "planType"));
    CHECK(error == "planType must be TIME, VOLUME or UNLIMITED (comma separated for more than one)");
    CHECK(values.empty());
    CHECK(!QueryUtils::parseCsvEnum("VOLUME,BOGUS", allowed, values, error, "planType"));
    CHECK(values.empty());
    CHECK(!QueryUtils::parseCsvEnum("VOLUME;UNLIMITED", allowed, values, error, "planType"));
}

DROGON_TEST(MagmaCheckoutIntentDtoServerSetsTenantAndSource)
{
    // The tenant and the channel are server-set; whatever the body says is
    // ignored, so a caller cannot pick another business or smuggle in a
    // channel marker.
    Json::Value json;
    json["zoneId"] = "zone-1";
    json["planId"] = "plan-1";
    json["mac"] = "AA:BB:CC:DD:EE:FF";
    json["msisdn"] = "0240000000";
    json["businessId"] = " biz-from-body ";
    json["source"] = "USSD";
    json["subscriberId"] = "sub-from-body";

    const auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(json);
    CHECK(dto.businessId.empty());
    CHECK(dto.source == "WEB");
    CHECK(dto.subscriberId.empty());
    CHECK(dto.zoneId == "zone-1");
}

DROGON_TEST(MagmaCheckoutIntentDtoBeneficiary)
{
    Json::Value json;
    json["zoneId"] = "zone-1";
    json["planId"] = "plan-1";
    json["mac"] = "AA:BB:CC:DD:EE:FF";
    json["beneficiaryMsisdn"] = "0241111111";
    json["beneficiaryName"] = "Ama Serwaa";

    const auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(json);
    CHECK(dto.beneficiaryMsisdn == "0241111111");
    CHECK(dto.beneficiaryName == "Ama Serwaa");

    Json::Value missing;
    const auto dto2 = data_support::dto::magma_net::CheckoutIntentDto::fromJson(missing);
    CHECK(dto2.beneficiaryMsisdn.empty());
    CHECK(dto2.source == "WEB");
}

DROGON_TEST(MagmaCheckoutIntentDtoProvider)
{
    // The USSD service passes the network the shortcode was dialed on; the
    // billing service maps it to the Hubtel MoMo channel. Parsing stays
    // lenient — unknown values are refused at the service boundary.
    Json::Value json;
    json["zoneId"] = "zone-1";
    json["planId"] = "plan-1";
    json["msisdn"] = "0244256444";
    json["provider"] = "mtn";
    json["beneficiaryMsisdn"] = "";

    const auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(json);
    CHECK(dto.provider == "mtn");

    Json::Value emptyZone;
    emptyZone["zoneId"] = "";
    emptyZone["planId"] = "plan-1";
    emptyZone["provider"] = "airtel";
    const auto dto2 = data_support::dto::magma_net::CheckoutIntentDto::fromJson(emptyZone);
    CHECK(dto2.zoneId.empty());
    CHECK(dto2.provider == "airtel");

    Json::Value missing;
    const auto dto3 = data_support::dto::magma_net::CheckoutIntentDto::fromJson(missing);
    CHECK(dto3.provider.empty());
}

DROGON_TEST(MagmaPortalPlanFilter)
{
    // The portal's active-plan list takes the same flexible vocabulary as the
    // admin catalogue: any case, spaces, several types, empty for "all".
    std::vector<std::string> types;
    std::string error;

    CHECK(PortalPlanRules::parsePlanTypeFilter("", types, error));
    CHECK(types.empty());
    CHECK(PortalPlanRules::planTypeFilterSql(types).empty());

    CHECK(PortalPlanRules::parsePlanTypeFilter("VOLUME", types, error));
    CHECK(types == std::vector<std::string>{"VOLUME"});
    CHECK(PortalPlanRules::planTypeFilterSql(types) == "VOLUME");

    CHECK(PortalPlanRules::parsePlanTypeFilter("unlimited", types, error));
    CHECK(types == std::vector<std::string>{"UNLIMITED"});

    CHECK(PortalPlanRules::parsePlanTypeFilter("time", types, error));
    CHECK(types == std::vector<std::string>{"TIME"});

    CHECK(PortalPlanRules::parsePlanTypeFilter("volume, UNLIMITED", types, error));
    CHECK(PortalPlanRules::planTypeFilterSql(types) == "VOLUME,UNLIMITED");

    // A value outside the schema is refused so the endpoint can answer 400.
    CHECK(!PortalPlanRules::parsePlanTypeFilter("HYBRID", types, error));
    CHECK(error == "planType must be TIME, VOLUME or UNLIMITED (comma separated for more than one)");
    CHECK(types.empty());
}

DROGON_TEST(MagmaPortalPlanRow)
{
    // A plan is on the portal only when it is both enabled and published.
    CHECK(PortalPlanRules::isListed(true, true));
    CHECK(!PortalPlanRules::isListed(false, true));   // deactivated
    CHECK(!PortalPlanRules::isListed(true, false));   // staff-only / internal

    // Exactly the five fields the portal renders, with price as a JSON number.
    const auto plan = PortalPlanRules::plan("p-1", "24 Hour Pass", "DAY-1", "TIME", "8.00");
    const Json::Value json = plan.toJson();
    CHECK(json.size() == 5u);
    CHECK(json["id"].asString() == "p-1");
    CHECK(json["name"].asString() == "24 Hour Pass");
    CHECK(json["planCode"].asString() == "DAY-1");
    CHECK(json["planType"].asString() == "TIME");
    CHECK(json["price"].isNumeric());
    CHECK(json["price"].asDouble() == 8.0);

    // NUMERIC text that cannot be read as a number must not throw.
    CHECK(PortalPlanRules::priceOf("120.00") == 120.0);
    CHECK(PortalPlanRules::priceOf("") == 0.0);
    CHECK(PortalPlanRules::priceOf("not-a-price") == 0.0);
    CHECK(PortalPlanRules::priceOf("8.00x") == 0.0);
}

DROGON_TEST(MagmaHubtelTransactionStatusDtoCamelCase)
{
    // Regression: the Hubtel txnstatus endpoint answers in camelCase
    // (`responseCode`, `data`, `data.status`), unlike the webhook, which uses
    // PascalCase. Parsing only PascalCase left every field empty, so a genuinely
    // paid charge looked like an empty status -- which reads as "pending" and
    // made the checkout webhook answer 400 Bad Request.
    const std::string body = R"({
        "message": "Successful",
        "responseCode": "0000",
        "data": {
            "date": "2026-12-06T12:44:07.6705031Z",
            "status": "Paid",
            "transactionId": "ea491a2b2dc54964a1761a3ec520eb69",
            "externalTransactionId": "95463632383",
            "paymentMethod": "mobilemoney",
            "clientReference": "MG-7dd6d20d7877",
            "amount": 0.1,
            "charges": 0,
            "isFulfilled": null
        }
    })";

    Json::Value json;
    Json::CharReaderBuilder builder;
    std::string errors;
    std::istringstream stream(body);
    REQUIRE(Json::parseFromStream(builder, stream, &json, &errors));

    const auto status = data_support::dto::TransactionStatusResponse::fromJson(json);
    CHECK(status.responseCode == "0000");
    // The state lives in `data.status`, not `data.transactionStatus`.
    CHECK(status.data.transactionStatusOrStatus() == "Paid");
    CHECK(status.data.transactionId == "ea491a2b2dc54964a1761a3ec520eb69");
    CHECK(status.data.clientReference == "MG-7dd6d20d7877");
    CHECK(status.data.networkTransactionId == "95463632383");
    CHECK(status.data.amount == 0.1);
}

DROGON_TEST(MagmaHubtelTransactionStatusDtoPascalCase)
{
    // The older/alternate spelling must keep parsing: both shapes are accepted.
    Json::Value json;
    json["ResponseCode"] = "0000";
    json["Status"] = "Success";
    json["Data"]["TransactionId"] = "tx-1";
    json["Data"]["TransactionStatus"] = "Paid";
    json["Data"]["Amount"] = 12.5;

    const auto status = data_support::dto::TransactionStatusResponse::fromJson(json);
    CHECK(status.responseCode == "0000");
    CHECK(status.status == "Success");
    CHECK(status.data.transactionStatusOrStatus() == "Paid");
    CHECK(status.data.transactionId == "tx-1");
    CHECK(status.data.amount == 12.5);

    // An absent payload must not invent a status or throw.
    const auto empty = data_support::dto::TransactionStatusResponse::fromJson(Json::Value(Json::nullValue));
    CHECK(empty.data.transactionStatusOrStatus().empty());
    CHECK(empty.data.amount == 0.0);
}

DROGON_TEST(MagmaHubtelWebCheckoutDtoCamelCase)
{
    // Same casing trap on the checkout initialisation response: Hubtel answers
    // in camelCase, so a PascalCase-only parse dropped the checkout URL.
    Json::Value json;
    json["responseCode"] = "0000";
    json["status"] = "Success";
    json["data"]["checkoutUrl"] = "https://pay.hubtel.example/checkout/1";
    json["data"]["checkoutId"] = "ck-1";
    json["data"]["checkoutDirectUrl"] = "https://pay.hubtel.example/direct/1";
    json["data"]["clientReference"] = "MG-9";

    const auto checkout = data_support::dto::HubtelWebCheckoutResponse::fromJson(json);
    CHECK(checkout.responseCode == "0000");
    CHECK(checkout.data.checkoutUrl == "https://pay.hubtel.example/checkout/1");
    CHECK(checkout.data.checkoutId == "ck-1");
    CHECK(checkout.data.checkoutDirectUrl == "https://pay.hubtel.example/direct/1");
    CHECK(checkout.data.clientReference == "MG-9");
}

DROGON_TEST(MagmaPartnerCallbackUrlPolicy)
{
    // The partner callbackUrl is supplied by a third party and used to make an
    // outbound request from inside our network, so it is validated up front.
    std::string url;
    std::string error;
    using data_support::services::magma::PartnerCallbackRules;

    CHECK(PartnerCallbackRules::validate("https://api.getflashx.com/ussd/payment-callback", url, error));
    CHECK(url == "https://api.getflashx.com/ussd/payment-callback");
    CHECK(PartnerCallbackRules::validate("  https://isp.example/pay-callback ", url, error));
    CHECK(url == "https://isp.example/pay-callback");  // trimmed
    CHECK(PartnerCallbackRules::validate("https://isp.example:8443/cb", url, error));

    CHECK(!PartnerCallbackRules::validate("", url, error));            // blank is the caller's job
    CHECK(!PartnerCallbackRules::validate("isp.example/cb", url, error));  // no scheme
    CHECK(!PartnerCallbackRules::validate("ftp://isp.example/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("https://", url, error));    // no host
    CHECK(!PartnerCallbackRules::validate("https://user:pw@isp.example/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("https://isp.example/a b", url, error));
    CHECK(!PartnerCallbackRules::validate("https://isp.example:port/cb", url, error));

    // Loopback / private / link-local targets would turn this into an SSRF.
    CHECK(!PartnerCallbackRules::validate("http://localhost/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("http://127.0.0.1/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("http://10.0.0.7/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("http://192.168.1.1/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("http://172.16.0.1/cb", url, error));
    CHECK(!PartnerCallbackRules::validate("http://169.254.169.254/latest/meta-data", url, error));
    CHECK(!PartnerCallbackRules::validate("http://[::1]/cb", url, error));
    CHECK(PartnerCallbackRules::validate("http://172.32.0.1/cb", url, error));  // outside 172.16/12
}

DROGON_TEST(MagmaPartnerCallbackPayload)
{
    // The documented partner payload: Amount as a money number, the plan code,
    // the payer's number in local form, and the beneficiary only when the plan
    // was bought for someone else.
    data_support::dto::magma_net::PartnerPaymentCallback callback;
    callback.amount = 0.2;
    callback.dataPlan = "DAY-1";
    callback.customerPhoneNo = "0244256444";
    callback.transactionReference = "MG-abc123";
    callback.zoneCode = "ACC-01";
    callback.status = "SUCCESS";

    const std::string wire =
        data_support::utils::JsonUtils::writeCompact(callback.toJson());
    const Json::Value json = callback.toJson();
    CHECK(json["Amount"].isNumeric());
    CHECK(json["Amount"].asDouble() == 0.2);
    CHECK(json["DataPlan"].asString() == "DAY-1");
    CHECK(json["CustomerPhoneNo"].asString() == "0244256444");
    // jsoncpp's default 17-digit writer would emit 0.20000000000000001 here.
    CHECK(wire.find("0.20000000000000001") == std::string::npos);
    CHECK(wire.find("\"Amount\":0.2") != std::string::npos);
    // Absent unless the buyer gifted the plan.
    CHECK(!json.isMember("BeneficiaryPhoneNumber"));

    callback.beneficiaryPhoneNumber = "0503789505";
    CHECK(callback.toJson()["BeneficiaryPhoneNumber"].asString() == "0503789505");
}

DROGON_TEST(MagmaPartnerCallbackMoneyFormat)
{
    using data_support::utils::JsonUtils;
    CHECK(JsonUtils::moneyText(0.2) == "0.2");
    CHECK(JsonUtils::moneyText(0.1) == "0.1");
    CHECK(JsonUtils::moneyText(5.0) == "5");
    CHECK(JsonUtils::moneyText(12.50) == "12.5");
    CHECK(JsonUtils::moneyText(0.0) == "0");
    CHECK(JsonUtils::moneyText(1234.56) == "1234.56");

    // The payer's number is handed to partners in local 0244/050 form.
    using data_support::utils::PhoneNumberFormatter;
    CHECK(PhoneNumberFormatter::formatPhoneNumberToLocal("233503789505") == "0503789505");
    CHECK(PhoneNumberFormatter::formatPhoneNumberToLocal("+233503789505") == "0503789505");
    CHECK(PhoneNumberFormatter::formatPhoneNumberToLocal("0503789505") == "0503789505");
}

DROGON_TEST(MagmaCheckoutIntentDtoCallbackUrl)
{
    // The USSD checkout request may carry the partner's callbackUrl. It is
    // optional; when absent the checkout must still parse.
    Json::Value json;
    json["zoneId"] = "zone-1";
    json["planId"] = "35dac097-12b6-401b-64d6-f648d82cf16d";
    json["msisdn"] = "233503789505";
    json["provider"] = "telecel";
    json["beneficiaryMsisdn"] = "";
    json["callbackUrl"] = "https://api.getflashx.com/ussd/payment-callback";

    const auto dto = data_support::dto::magma_net::CheckoutIntentDto::fromJson(json);
    CHECK(dto.callbackUrl == "https://api.getflashx.com/ussd/payment-callback");
    CHECK(dto.provider == "telecel");

    Json::Value withoutCallback;
    withoutCallback["planId"] = "plan-1";
    CHECK(data_support::dto::magma_net::CheckoutIntentDto::fromJson(withoutCallback)
              .callbackUrl.empty());
}
