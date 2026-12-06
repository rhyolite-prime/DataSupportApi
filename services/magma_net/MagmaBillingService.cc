//
// MagmaNet — checkout, payment reconciliation, activation and invoicing.
//

#include "MagmaBillingService.h"

#include <bcrypt.h>

#include <cmath>
#include <iomanip>
#include <sstream>

#include "dto/DirectReceiveMoneyDto.h"
#include "MagmaAccountRules.h"
#include "MagmaFeeRules.h"
#include "MagmaPartnerCallbackRules.h"
#include "MagmaRadiusService.h"
#include "MagmaSettings.h"
#include "plugins/DataSupportServicePlugin.h"
#include "services/hubtel_api/HubtelApi.h"
#include "services/magma_sms/MagmaSmsService.h"
#include "MagmaSubscriberService.h"
#include "MagmaSupport.h"
#include "services/magma_pay/MagmaPayService.h"
#include "utils/DbUtils.h"
#include "utils/HmacUtils.h"
#include "utils/JsonUtils.h"
#include "utils/PathUtils.h"
#include "utils/PhoneNumberFormatter.h"
#include "utils/RouterOsClient.h"

using namespace drogon;
using namespace data_support::utils;

namespace data_support::services {

    namespace {
        struct TaxSplit {
            double total = 0;
            double net = 0;
            double tax = 0;
            Json::Value breakdown = Json::Value(Json::objectValue);
        };

        TaxSplit splitTax(double amount, bool taxInclusive) {
            const auto &settings = MagmaSettings::instance();
            const double rate = settings.vatRate + settings.nhilRate + settings.getFundRate;
            TaxSplit split;
            split.total = amount;
            if (taxInclusive) {
                split.net = amount / (1.0 + rate);
                split.tax = amount - split.net;
            } else {
                split.net = amount;
                split.tax = amount * rate;
                split.total = amount + split.tax;
            }
            split.breakdown["vat"] = settings.vatRate * (taxInclusive ? split.net : amount);
            split.breakdown["nhil"] = settings.nhilRate * (taxInclusive ? split.net : amount);
            split.breakdown["getFund"] = settings.getFundRate * (taxInclusive ? split.net : amount);
            split.breakdown["total_tax"] = split.tax;
            return split;
        }

        std::string reference(const std::string &prefix) {
            return prefix + "-" + HmacUtils::randomHex(6);
        }

        // 6-digit default PIN for freshly credited accounts (no leading zero).
        // Policy allows 4-8 digits (see MagmaAccountRules::pinProblem).
        std::string randomDefaultPin() {
            const auto bytes = HmacUtils::randomBytes(4);
            uint32_t value = 0;
            for (unsigned char byte : bytes) {
                value = (value << 8) | byte;
            }
            return std::to_string(100000u + (value % 900000u));
        }

        std::string normaliseMsisdn(const std::string &raw) {
            const std::string formatted = PhoneNumberFormatter::formatPhoneNumber(raw);
            return formatted.empty() ? trimCopy(raw) : formatted;
        }


        Task<Json::Value> loadIntent(const std::string &intentId) {
            Json::Value result;
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT i.*, z.zone_code, z.name AS zone_name, z.business_id, z.status AS zone_status, "
                "p.plan_code, p.name AS plan_name, p.plan_type, p.duration_minutes, p.data_cap_mb, "
                "p.down_kbps, p.up_kbps, p.device_limit, p.price, p.validity_days, p.tax_inclusive, "
                "host(d.tunnel_ip) AS tunnel_ip, d.rest_scheme, d.rest_port, d.api_username, d.api_secret_ciphertext "
                "FROM magma_checkout_intents i "
                "JOIN magma_zones z ON z.id=i.zone_id "
                "JOIN magma_data_plans p ON p.id=i.plan_id "
                "LEFT JOIN LATERAL (SELECT * FROM magma_devices WHERE zone_id=z.id AND role='GATEWAY' "
                "  ORDER BY (status='ONLINE') DESC NULLS LAST LIMIT 1) d ON true "
                "WHERE i.id=$1", intentId);
            if (!rows.empty()) {
                result = jsonRow(rows[0]);
            }
            co_return result;
        }

        Task<std::string> ensureSubscribedTransaction(const std::string &transactionId,
                                                       const std::string &subscriptionId) {
            try {
                auto db = app().getDbClient();
                co_await db->execSqlCoro(
                    "UPDATE magma_transactions SET status='SUCCESS', paid_at=COALESCE(paid_at, now()), "
                    "subscription_id=$2, updated_at=now() WHERE id=$1", transactionId, subscriptionId);
            } catch (const std::exception &e) {
                LOG_ERROR << "[MagmaNet] transaction finalise error: " << e.what();
            }
            co_return subscriptionId;
        }
    }

    MagmaBillingService::MagmaBillingService(MagmaRadiusService &radius,
                                             MagmaSubscriberService &subscribers,
                                             MagmaPayService &payments,
                                             MagmaSmsService &sms)
        : radius_(radius), subscribers_(subscribers), payments_(payments), sms_(sms) {}

    Task<std::string> MagmaBillingService::createPaidSubscription(
        const std::string &businessId,
        const std::string &subscriberId,
        const std::string &planId,
        const std::string &zoneId,
        const std::string &paymentId,
        const std::string &voucherId,
        const std::string &agentId,
        double paidAmount) {
        try {
            auto db = app().getDbClient();
            auto planRows = co_await db->execSqlCoro(
                "SELECT * FROM magma_data_plans WHERE id=$1 AND business_id=$2", planId, businessId);
            if (planRows.empty()) {
                co_return "";
            }
            const auto &plan = planRows[0];
            const std::string planType = plan["plan_type"].as<std::string>();
            const int durationMinutes = plan["duration_minutes"].isNull()
                                            ? 0 : plan["duration_minutes"].as<int>();
            const int64_t capMb = plan["data_cap_mb"].isNull()
                                      ? 0 : plan["data_cap_mb"].as<int64_t>();
            const int validityDays = plan["validity_days"].as<int>();

            Json::Value snapshot;
            snapshot["plan_id"] = planId;
            snapshot["plan_code"] = plan["plan_code"].as<std::string>();
            snapshot["name"] = plan["name"].as<std::string>();
            snapshot["plan_type"] = planType;
            snapshot["duration_minutes"] = durationMinutes;
            snapshot["data_cap_mb"] = static_cast<int64_t>(capMb);
            snapshot["down_kbps"] = plan["down_kbps"].as<int>();
            snapshot["up_kbps"] = plan["up_kbps"].as<int>();
            snapshot["price"] = plan["price"].as<std::string>();
            snapshot["paid_amount"] = paidAmount;
            snapshot["validity_days"] = validityDays;

            const std::string subscriptionId = newId();
            const std::string radiusSecret = HmacUtils::randomHex(24);
            const std::string secretCipher = magma::encryptSecret(radiusSecret);

            // A subscriber with a password or a PIN owns an account: the purchase
            // becomes a credit. If something is already running, the new bundle
            // queues behind it (FIFO) instead of replacing it. The PIN never
            // reaches RADIUS — this only gates bundle accounting.
            auto subscriberRows = co_await db->execSqlCoro(
                "SELECT msisdn, password_hash, pin_hash FROM magma_subscribers WHERE id=$1 AND business_id=$2",
                subscriberId, businessId);
            const bool hasCredential = !subscriberRows.empty() &&
                                       (!subscriberRows[0]["password_hash"].isNull() ||
                                        !subscriberRows[0]["pin_hash"].isNull());
            const bool accountMode = !subscriberRows.empty() &&
                                     !subscriberRows[0]["msisdn"].isNull() &&
                                     hasCredential;
            bool activateNow = true;
            int queuePosition = 0;
            if (accountMode) {
                const auto inForce = co_await magma::loadBundleInForce(subscriberId);
                activateNow = !inForce.valid;
                auto queued = co_await db->execSqlCoro(
                    "SELECT COALESCE(MAX(queue_position),0) + 1 AS next FROM magma_subscriptions "
                    "WHERE subscriber_id=$1", subscriberId);
                queuePosition = queued.empty() ? 1 : queued[0]["next"].as<int>();
            }
            const std::string status = activateNow ? "ACTIVE" : "QUEUED";
            const std::string radiusUsername = accountMode ? ("acct:" + subscriptionId)
                                                           : ("mg:" + subscriptionId);

            const int64_t remainingMb = planType == "VOLUME" ? capMb : -1;
            auto inserted = co_await db->execSqlCoro(
                "INSERT INTO magma_subscriptions (id, business_id, subscriber_id, plan_id, zone_id, "
                "radius_username, radius_secret_ct, status, purchased_minutes, purchased_mb, remaining_mb, "
                "queue_position, starts_at, expires_at, activated_at, plan_snapshot, payment_id, voucher_id, agent_id) "
                "VALUES ($1,$2,$3,$4,$5,$6,$7,$8::text,$9,$10,NULLIF($11::bigint,-1),$12, "
                "CASE WHEN $8::text='ACTIVE' THEN now() ELSE NULL END, "
                "now() + CASE WHEN $13='TIME' THEN ($14 * interval '1 minute') "
                "             ELSE ($15 * interval '1 day') END, "
                "CASE WHEN $8::text='ACTIVE' THEN now() ELSE NULL END, $16, "
                "NULLIF($17,'')::uuid, NULLIF($18,'')::uuid, NULLIF($19,'')::uuid) "
                "RETURNING id, radius_username, expires_at",
                subscriptionId, businessId, subscriberId, planId, zoneId, radiusUsername,
                secretCipher, status, sqlInt(durationMinutes), sqlInt(capMb), sqlInt(remainingMb),
                sqlInt(queuePosition), planType,
                sqlInt(durationMinutes), sqlInt(validityDays),
                toJsonString(snapshot), paymentId, voucherId, agentId);

            co_await db->execSqlCoro(
                "UPDATE magma_subscribers SET last_seen_at=now() WHERE id=$1", subscriberId);

            if (activateNow) {
                // Assign the awaited result directly instead of picking between two
                // co_await operands with a conditional operator: the ternary
                // materialises a temporary whose destruction raced the local's own
                // teardown (double free in the DbLoop thread on the checkout path).
                dto::BaseApiResponse projection;
                if (accountMode) {
                    projection = co_await radius_.refreshAccount(businessId, subscriberId);
                } else {
                    projection = co_await radius_.projectSubscription(businessId, subscriptionId);
                }
                if (!projection.success) {
                    Json::Value payload;
                    payload["subscription_id"] = subscriptionId;
                    payload["businessId"] = businessId;
                    co_await magma::enqueueOutbox("RADIUS_PROVISION", subscriptionId, payload);
                    LOG_WARN << "[MagmaNet] deferred RADIUS projection for " << subscriptionId;
                }
            }

            int64_t allowanceMinutes = durationMinutes;
            int64_t allowanceMb = capMb;
            (void)allowanceMinutes;
            (void)allowanceMb;

            co_return subscriptionId;
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] createPaidSubscription error: " << e.what();
            co_return "";
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::createCheckoutIntent(
        const dto::magma_net::CheckoutIntentDto &dto) {
        // The caller's ClientId/ClientSecret resolves to exactly one business;
        // the DTO's businessId is set by the controller from those credentials,
        // and the zone/plan/subscriber must all live inside that tenant.
        if (dto.businessId.empty() || !isUuid(dto.businessId)) {
            co_return errorResponse("A business context is required");
        }
        // Where the checkout originated decides how payment is started and
        // whether a device MAC is required (USSD buyers are on a phone
        // session, not a hotspot device). Server-set; never from the body.
        const std::string source =
            lowerCopy(trimCopy(dto.source)) == "ussd" ? "USSD" : "WEB";
        // USSD callers pass `provider` — the network the shortcode was dialed
        // on ('mtn' | 'vodafone' | 'telecel' | 'airtel'). Map it to a canonical
        // payment method; an unrecognised network is refused, never guessed.
        // Without one we keep the MOMO_MTN default (or an explicit
        // paymentMethod) for backwards compatibility.
        std::string paymentMethod = dto.paymentMethod;
        if (source == "USSD") {
            const std::string provider = lowerCopy(trimCopy(dto.provider));
            if (!provider.empty()) {
                if (provider == "mtn") {
                    paymentMethod = "MOMO_MTN";
                } else if (provider == "vodafone") {
                    paymentMethod = "MOMO_VODAFONE";
                } else if (provider == "telecel") {
                    paymentMethod = "MOMO_TELECEL";
                } else if (provider == "airtel") {
                    paymentMethod = "MOMO_AIRTELTIGO";
                } else {
                    co_return errorResponse(
                        "Unsupported provider. Use mtn, vodafone, telecel or airtel.");
                }
            }
        }
        // The plan and zone arrive by row id; the codes are resolved below.
        // The zone may be empty on USSD (the buyer dialed a shared shortcode):
        // the tenant's oldest LIVE zone is billed instead. WEB requires one.
        if (dto.planId.empty() || (source == "WEB" && (dto.zoneId.empty() || dto.mac.empty()))) {
            co_return errorResponse(source == "WEB"
                                        ? "zoneId, planId and mac are required"
                                        : "planId is required");
        }
        if ((!dto.zoneId.empty() && !isUuid(dto.zoneId)) || !isUuid(dto.planId)) {
            co_return errorResponse("zoneId and planId must be valid ids");
        }
        const bool authenticated = !dto.subscriberId.empty();
        if (authenticated && !isUuid(dto.subscriberId)) {
            co_return errorResponse("Invalid subscriber session");
        }
        // The account flow takes identity from the JWT; the msisdn on the
        // account is authoritative. The guest flow registers the buyer from
        // their phone number, so one is required no matter the payment method.
        const std::string msisdn = normaliseMsisdn(dto.msisdn);
        if (!authenticated) {
            if (!data_support::utils::PhoneNumberFormatter::isValidPhoneNumber(msisdn)) {
                co_return errorResponse("Enter a valid phone number");
            }
        }
        // Buy-for-someone-else: the buyer (authenticated account or guest
        // phone number) pays; the plan is credited to the beneficiary. When the
        // beneficiary already has an account it is topped up, otherwise a fresh
        // account is opened for them. Validated early; the comparison against
        // the resolved payer happens after account lookup.
        const std::string beneficiaryMsisdn = normaliseMsisdn(dto.beneficiaryMsisdn);
        if (!dto.beneficiaryMsisdn.empty() &&
            !data_support::utils::PhoneNumberFormatter::isValidPhoneNumber(beneficiaryMsisdn)) {
            co_return errorResponse("Enter a valid beneficiary phone number");
        }
        if (source == "USSD" && msisdn.empty()) {
            // The MoMo prompt is pushed to the payer's own number.
            co_return errorResponse("Phone number is required");
        }

        // An integrating partner may ask to be told the result. The URL is
        // optional (absent -> no partner callback is ever fired) but, when
        // present, it must be a public http(s) endpoint: it is used for an
        // outbound request from inside our network, so a bad value is refused
        // at the boundary rather than retried forever by the outbox.
        std::string partnerCallbackUrl;
        if (!trimCopy(dto.callbackUrl).empty()) {
            std::string validationError;
            if (!magma::PartnerCallbackRules::validate(dto.callbackUrl, partnerCallbackUrl,
                                                       validationError)) {
                co_return errorResponse(validationError);
            }
        }

        // Device-keyed throttle only when a device exists (USSD has none); the
        // phone number below applies to every channel.
        const bool allowed = dto.mac.empty()
                                 ? true
                                 : co_await magma::rateLimit("checkout:" + dto.mac, 10, 600);
        if (!allowed) {
            co_return errorResponse("Too many payment attempts. Please wait a few minutes.");
        }
        if (!authenticated) {
            const bool allowedPhone = co_await magma::rateLimit("checkout:msisdn:" + msisdn, 10, 600);
            if (!allowedPhone) {
                co_return errorResponse("Too many payment attempts. Please wait a few minutes.");
            }
        }

        try {
            auto db = app().getDbClient();

            // USSD buyers dial a shared shortcode with no zone in sight:
            // bill the tenant's oldest LIVE zone (the provisioned default,
            // matching MagmaAccountService's fallback).
            std::string effectiveZoneId = dto.zoneId;
            if (effectiveZoneId.empty()) {
                auto defaultZones = co_await db->execSqlCoro(
                    "SELECT id FROM magma_zones WHERE business_id=$1 AND status='LIVE' "
                    "ORDER BY created_at ASC LIMIT 1", dto.businessId);
                if (defaultZones.empty()) {
                    co_return errorResponse("No live zone is configured for this business");
                }
                effectiveZoneId = defaultZones[0]["id"].as<std::string>();
            }
            auto zoneRows = co_await db->execSqlCoro(
                "SELECT id, business_id, zone_code, name, status FROM magma_zones "
                "WHERE id=$1 AND business_id=$2 LIMIT 1", effectiveZoneId, dto.businessId);
            if (zoneRows.empty()) {
                co_return errorResponse("Unknown zone");
            }
            const std::string zoneId = zoneRows[0]["id"].as<std::string>();
            const std::string zoneCode = zoneRows[0]["zone_code"].as<std::string>();
            const std::string businessId = zoneRows[0]["business_id"].as<std::string>();
            const std::string zoneStatus = zoneRows[0]["status"].as<std::string>();
            if (zoneStatus != "LIVE") {
                co_return errorResponse("This zone is not selling plans right now");
            }

            auto planRows = co_await db->execSqlCoro(
                "SELECT p.* FROM magma_data_plans p "
                "WHERE p.business_id=$1 AND p.id=$2 AND p.is_active AND p.is_public "
                "AND (NOT EXISTS (SELECT 1 FROM magma_plan_zones pz WHERE pz.plan_id=p.id) "
                "     OR EXISTS (SELECT 1 FROM magma_plan_zones pz WHERE pz.plan_id=p.id AND pz.zone_id=$3))",
                businessId, dto.planId, zoneId);
            if (planRows.empty()) {
                co_return errorResponse("Plan is not available in this zone");
            }
            const std::string planId = planRows[0]["id"].as<std::string>();
            const std::string planCode = planRows[0]["plan_code"].as<std::string>();
            const double price = std::stod(planRows[0]["price"].as<std::string>());

            // USSD checkout has no hotspot device MAC; only perform this check
            // when a device identity was supplied (WEB checkout).
            if (!dto.mac.empty() && co_await subscribers_.isDeviceBlocked(businessId, dto.mac)) {
                co_return errorResponse("This device has been blocked. Contact support.");
            }

            // Resolve the subscriber. Authenticated checkout: the id came from a
            // verified JWT — confirm the row still exists and is ACTIVE, then take
            // name/email/msisdn from the row (the token's copy can be stale).
            // Guest checkout: find-or-create the subscriber for this phone number.
            std::string subscriberId = dto.subscriberId;
            std::string subscriberMsisdn = msisdn;
            std::string subscriberName = dto.customerName;
            std::string subscriberEmail = dto.email;
            if (authenticated) {
                auto rows = co_await db->execSqlCoro(
                    "SELECT id, msisdn, full_name, email, status FROM magma_subscribers "
                    "WHERE id=$1 AND business_id=$2 LIMIT 1", dto.subscriberId, businessId);
                if (rows.empty()) {
                    co_return errorResponse("Account not found");
                }
                if (rows[0]["status"].as<std::string>() != "ACTIVE") {
                    co_return errorResponse("This account is suspended. Contact support.");
                }
                subscriberMsisdn = rows[0]["msisdn"].isNull() ? ""
                                                              : normaliseMsisdn(rows[0]["msisdn"].as<std::string>());
                subscriberName = rows[0]["full_name"].isNull() ? ""
                                                               : rows[0]["full_name"].as<std::string>();
                subscriberEmail = rows[0]["email"].isNull() ? "" : rows[0]["email"].as<std::string>();
                if (subscriberMsisdn.empty() && lowerCopy(paymentMethod) != "card") {
                    co_return errorResponse("This account has no phone number. Add one before paying with mobile money.");
                }
            } else {
                subscriberId = co_await subscribers_.ensureSubscriber(
                    businessId, msisdn, dto.customerName, dto.email, zoneId);
                if (subscriberId.empty()) {
                    co_return errorResponse("Unable to create the customer record");
                }
                auto rows = co_await db->execSqlCoro(
                    "SELECT status FROM magma_subscribers WHERE id=$1 LIMIT 1", subscriberId);
                if (rows.empty() || rows[0]["status"].as<std::string>() != "ACTIVE") {
                    co_return errorResponse("This account is suspended. Contact support.");
                }
                subscriberMsisdn = msisdn;
            }

            // The payer's number: whose wallet the MoMo prompt goes to. For
            // authenticated checkouts the account's number wins over the body's.
            const std::string payerMsisdn = subscriberMsisdn.empty() ? msisdn : subscriberMsisdn;
            // The payer's display details (the MoMo/checkout prompt shows them);
            // captured before the buy-for-someone-else override.
            const std::string payerName = subscriberName;
            const std::string payerEmail = subscriberEmail;

            // Buy-for-someone-else: resolve (or open) the beneficiary account
            // the plan will be credited to. The payer keeps their own money and
            // identity; the credited account is what lands on the intent.
            const bool buyForSomeoneElse =
                !beneficiaryMsisdn.empty() && beneficiaryMsisdn != payerMsisdn;
            if (buyForSomeoneElse) {
                auto rows = co_await db->execSqlCoro(
                    "SELECT id, status FROM magma_subscribers "
                    "WHERE business_id=$1 AND msisdn=$2 LIMIT 1",
                    businessId, beneficiaryMsisdn);
                if (!rows.empty()) {
                    if (rows[0]["status"].as<std::string>() != "ACTIVE") {
                        co_return errorResponse(
                            "The beneficiary's account is suspended. Contact support.");
                    }
                    subscriberId = rows[0]["id"].as<std::string>();
                } else {
                    subscriberId = co_await subscribers_.ensureSubscriber(
                        businessId, beneficiaryMsisdn, dto.beneficiaryName, "", zoneId);
                    if (subscriberId.empty()) {
                        co_return errorResponse("Unable to create the beneficiary account");
                    }
                }
                subscriberMsisdn = beneficiaryMsisdn;
                // The credited account's display details come from the DB at
                // provisioning time; the payer prompt already captured its own.
            }

            const bool taxInclusive = planRows[0]["tax_inclusive"].isNull()
                                          ? true
                                          : planRows[0]["tax_inclusive"].as<bool>();
            const TaxSplit tax = splitTax(price, taxInclusive);
            const Json::Value businessConfiguration = co_await magma::businessConfig(businessId);
            magma::TransactionFeeSplit fee;
            if (!magma::calculateTransactionFee(businessConfiguration, price, tax.net, fee)) {
                co_return errorResponse(
                    "Invalid HubtelPaymentApi.FeesInPercentage configuration; use a number from 0 to 100");
            }

            const std::string intentId = newId();
            const std::string transactionId = newId();
            const std::string internalReference = reference("MG");
            const std::string provider = "HUBTEL";

            co_await db->execSqlCoro(
                "INSERT INTO magma_checkout_intents (id, business_id, zone_id, plan_id, mac_address, "
                "ip_address, msisdn, subscriber_id, transaction_id, status, source, expires_at, "
                "callback_url, partner_callback_status) "
                "VALUES ($1,$2,$3,$4,NULLIF($5,'')::macaddr, NULLIF($6,'')::inet, NULLIF($7,''), $8,$9,'NEW', $10, "
                "now() + ($11 * interval '1 second'), NULLIF($12,''), NULLIF($13,''))",
                intentId, businessId, zoneId, planId, dto.mac, dto.ip, subscriberMsisdn, subscriberId,
                transactionId, source, sqlInt(MagmaSettings::instance().checkoutTtlSeconds),
                partnerCallbackUrl, partnerCallbackUrl.empty() ? "" : "PENDING");

            co_await db->execSqlCoro(
                "INSERT INTO magma_transactions (id, business_id, subscriber_id, purpose, amount, "
                "transaction_fee, tax_amount, net_amount, tax_breakdown, payment_method, provider, "
                "internal_reference, status, payer_msisdn) "
                "VALUES ($1,$2,$3,'BUNDLE',$4,$5,$6,$7,$8,$9,$10,$11,'PENDING',$12)",
                transactionId, businessId, subscriberId, price, fee.fee, tax.tax, fee.net,
                toJsonString(tax.breakdown), paymentMethod, provider, internalReference,
                payerMsisdn);

            const std::string callbackUrl =
                MagmaSettings::instance().apiBaseUrl + "/api/v1/magma/webhooks/hubtel/checkout";

            // Kick off payment. Either way the caller learns how the buyer is
            // expected to pay:
            //   WEB  — Hubtel hosted checkout; the response carries the URL the
            //          frontend redirects to (handles MoMo and card alike).
            //   USSD — Hubtel direct receive money; the response carries the
            //          prompt message the USSD menu reads out ("Approve the
            //          prompt... dial *170# to resume").
            const std::string planName = planRows[0]["name"].as<std::string>();
            PaymentInitiation payment;
            if (MagmaSettings::instance().sandboxPayments) {
                payment.success = true;
                payment.provider = "SANDBOX";
                payment.providerReference = "SBX-" + internalReference;
                payment.instruction = "Sandbox payment auto-approved";
                payment.message = "Sandbox mode: payment approved without contacting Hubtel";
                payment.targetUrl = "";
            } else if (source == "USSD") {
                auto plugin = drogon::app().getPlugin<data_support::plugins::DataSupportServicePlugin>();
                auto &hubtel = plugin->getHubtelApi();
                const std::string channel = MagmaPayService::normaliseChannel(paymentMethod);
                dto::DirectReceiveMoneyDto receiveDto;
                receiveDto.setCustomerName(payerName.empty() ? "MagmaNet Customer" : payerName);
                receiveDto.setCustomerMsisdn(payerMsisdn);
                receiveDto.setCustomerEmail(payerEmail.empty() ? "customer@magmanet.gh" : payerEmail);
                receiveDto.setAmount(price);
                receiveDto.setPrimaryCallbackUrl(callbackUrl);
                receiveDto.setDescription("MagmaNet " + planName);
                receiveDto.setProvider(channel);
                receiveDto.setChannel(channel);
                receiveDto.setClientReference(internalReference);
                auto hb = co_await hubtel.initializeDirectReceiveMoney(businessId, receiveDto);
                payment.provider = "HUBTEL";
                payment.providerReference = internalReference;
                payment.success = (hb.code == 0);
                payment.instruction = hb.message;
                payment.message = hb.message;
            } else {
                auto plugin = drogon::app().getPlugin<data_support::plugins::DataSupportServicePlugin>();
                auto &hubtel = plugin->getHubtelApi();
                dto::HubtelWebCheckoutDto checkoutDto;
                checkoutDto.phoneNo = payerMsisdn;
                checkoutDto.totalAmount = price;
                checkoutDto.description = "MagmaNet " + planName;
                checkoutDto.callbackUrl = callbackUrl;
                // Where the buyer lands after Hubtel is done. The portal SPA
                // should route ?payment=complete|cancelled to a result page;
                // until then the portal home is a safe landing.
                checkoutDto.returnUrl = MagmaSettings::instance().portalBaseUrl + "/?payment=complete";
                checkoutDto.cancellationUrl = MagmaSettings::instance().portalBaseUrl + "/?payment=cancelled";
                checkoutDto.clientReference = internalReference;
                auto hb = co_await hubtel.initializeWebCheckout(businessId, checkoutDto);
                payment.provider = "HUBTEL";
                payment.providerReference = internalReference;
                payment.success = (hb.code == 0 && !hb.checkoutUrl.empty());
                payment.targetUrl = hb.checkoutUrl;
                payment.instruction = "Complete the payment on the Hubtel checkout page.";
                payment.message = hb.message;
            }

            if (!payment.success) {
                co_await db->execSqlCoro(
                    "UPDATE magma_transactions SET status='FAILED', failure_reason=$2, updated_at=now() "
                    "WHERE id=$1", transactionId, payment.message);
                co_await db->execSqlCoro(
                    "UPDATE magma_checkout_intents SET status='FAILED', updated_at=now() WHERE id=$1",
                    intentId);
                co_return errorResponse(payment.message.empty()
                                            ? "Unable to start the payment"
                                            : payment.message);
            }

            co_await db->execSqlCoro(
                "UPDATE magma_transactions SET provider_reference=$2, updated_at=now() WHERE id=$1",
                transactionId,
                payment.providerReference.empty() ? internalReference : payment.providerReference);
            co_await db->execSqlCoro(
                "UPDATE magma_checkout_intents SET status='AWAITING_PAYMENT', updated_at=now() "
                "WHERE id=$1", intentId);

            Json::Value result;
            result["intentId"] = intentId;
            result["transactionId"] = transactionId;
            result["internalReference"] = internalReference;
            result["amount"] = price;
            result["transactionFeePercentage"] = fee.percentage;
            result["transactionFee"] = fee.fee;
            result["netAmount"] = fee.net;
            result["currency"] = MagmaSettings::instance().defaultCurrency;
            result["plan"] = planCode;
            result["planId"] = planId;
            result["zoneId"] = zoneId;
            result["zoneCode"] = zoneCode;
            result["planName"] = planRows[0]["name"].as<std::string>();
            result["provider"] = payment.provider;
            result["providerReference"] = payment.providerReference;
            result["instruction"] = payment.instruction;
            result["targetUrl"] = payment.targetUrl;
            result["source"] = source;
            if (source == "USSD") {
                // The USSD menu reads this message out to the caller.
                result["message"] = payment.message;
                result["channel"] = MagmaPayService::normaliseChannel(paymentMethod);
            } else {
                // The web frontend redirects the buyer to this URL.
                result["checkoutUrl"] = payment.targetUrl;
            }
            result["sandbox"] = MagmaSettings::instance().sandboxPayments;

            // Sandbox: settle immediately so the portal flow can be exercised end to end.
            if (payment.provider == "SANDBOX") {
                auto completed = co_await completeCheckout(intentId, payment.providerReference,
                                                           Json::Value(Json::objectValue));
                if (!completed.success) {
                    co_return completed;
                }
                result["sandbox"] = true;
                result["status"] = "PROVISIONED";
                result["subscription"] = completed.result;
                co_return okResponse("Sandbox payment approved and plan activated", result);
            }

            co_return okResponse("Payment initiated", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] createCheckoutIntent error: " << e.what();
            co_return errorResponse("Unable to start checkout");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::getCheckoutStatus(const std::string &intentId,
                                                                      const std::string &businessId) {
        try {
            auto db = app().getDbClient();
            // When the caller supplies a tenant (the portal does, always), the
            // intent must belong to it — cross-tenant reads are refused without
            // revealing whether the id exists. `$2=''` means "unscoped" for the
            // internal payment-completion path; the text comparison stays valid.
            auto rows = co_await db->execSqlCoro(
                "SELECT i.id, i.status, i.expires_at, i.mac_address, i.login_attempts, i.source, "
                "t.status AS payment_status, t.amount, t.provider, t.internal_reference, "
                "s.id AS subscription_id, s.status AS subscription_status, s.expires_at AS subscription_expires, "
                "s.used_mb, s.purchased_mb, s.used_seconds, s.purchased_minutes, p.name AS plan_name, "
                "p.plan_type, z.zone_code "
                "FROM magma_checkout_intents i "
                "LEFT JOIN magma_transactions t ON t.id=i.transaction_id "
                "LEFT JOIN magma_subscriptions s ON s.id=(SELECT id FROM magma_subscriptions "
                "   WHERE subscriber_id=i.subscriber_id AND zone_id=i.zone_id "
                "   ORDER BY created_at DESC LIMIT 1) "
                "JOIN magma_data_plans p ON p.id=i.plan_id "
                "JOIN magma_zones z ON z.id=i.zone_id "
                "WHERE i.id=$1 AND ($2='' OR z.business_id::text=$2)", intentId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Checkout not found");
            }
            Json::Value result = jsonRow(rows[0]);
            const std::string status = result.get("status", "").asString();
            result["ready_to_login"] = status == "PROVISIONED";
            co_return okResponse("Checkout status", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] getCheckoutStatus error: " << e.what();
            co_return errorResponse("Unable to read checkout status");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::completeCheckout(
        const std::string &intentId, const std::string &providerReference,
        const Json::Value &rawCallback) {
        try {
            auto db = app().getDbClient();

            auto claimed = co_await db->execSqlCoro(
                "UPDATE magma_checkout_intents SET status='PAID', updated_at=now() "
                "WHERE id=$1 AND status IN ('NEW','AWAITING_PAYMENT') RETURNING *", intentId);
            if (claimed.empty()) {
                auto existing = co_await db->execSqlCoro(
                    "SELECT status FROM magma_checkout_intents WHERE id=$1", intentId);
                if (!existing.empty() &&
                    existing[0]["status"].as<std::string>() == "PROVISIONED") {
                    auto status = co_await getCheckoutStatus(intentId);
                    co_return okResponse("Checkout already provisioned", status.result);
                }
                co_return errorResponse("Checkout is not payable in its current state");
            }

            const auto &intent = claimed[0];
            const std::string businessId = intent["business_id"].as<std::string>();
            const std::string zoneId = intent["zone_id"].as<std::string>();
            const std::string planId = intent["plan_id"].as<std::string>();
            const std::string subscriberId = intent["subscriber_id"].as<std::string>();
            const std::string transactionId = intent["transaction_id"].as<std::string>();
            const std::string mac = intent["mac_address"].as<std::string>();

            auto txRows = co_await db->execSqlCoro(
                "SELECT amount, payer_msisdn FROM magma_transactions WHERE id=$1", transactionId);
            const double amount = txRows.empty()
                                      ? 0
                                      : std::stod(txRows[0]["amount"].as<std::string>());
            const std::string payerMsisdn =
                txRows.empty() || txRows[0]["payer_msisdn"].isNull()
                    ? ""
                    : normaliseMsisdn(txRows[0]["payer_msisdn"].as<std::string>());

            const std::string subscriptionId = co_await createPaidSubscription(
                businessId, subscriberId, planId, zoneId, transactionId, "", "", amount);
            if (subscriptionId.empty()) {
                // Keep the intent retryable so a provider callback or the
                // reconciliation job can provision once the fault clears.
                co_await db->execSqlCoro(
                    "UPDATE magma_checkout_intents SET status='AWAITING_PAYMENT', updated_at=now() "
                    "WHERE id=$1", intentId);
                co_return errorResponse("Unable to activate the plan");
            }

            co_await db->execSqlCoro(
                "UPDATE magma_checkout_intents SET status='PROVISIONED', updated_at=now() WHERE id=$1",
                intentId);

            co_await ensureSubscribedTransaction(transactionId, subscriptionId);

            // Who the bundle was credited to (the intent's subscriber) and
            // whether the payer is the same person. Buy-for-someone-else
            // purchases must not pin the buyer's hotspot device to the
            // beneficiary's account.
            std::string creditedMsisdn, creditedName;
            bool creditedHasPassword = false, creditedHasPin = false;
            auto whoRows = co_await db->execSqlCoro(
                "SELECT msisdn, full_name, password_hash, pin_hash "
                "FROM magma_subscribers WHERE id=$1", subscriberId);
            if (!whoRows.empty()) {
                creditedMsisdn = whoRows[0]["msisdn"].isNull()
                                     ? ""
                                     : normaliseMsisdn(whoRows[0]["msisdn"].as<std::string>());
                creditedName = whoRows[0]["full_name"].isNull()
                                   ? ""
                                   : whoRows[0]["full_name"].as<std::string>();
                creditedHasPassword = !whoRows[0]["password_hash"].isNull();
                creditedHasPin = !whoRows[0]["pin_hash"].isNull();
            }
            const bool buyForSomeoneElse =
                !payerMsisdn.empty() && !creditedMsisdn.empty() && payerMsisdn != creditedMsisdn;

            if (!mac.empty()) {
                if (!buyForSomeoneElse) {
                    co_await subscribers_.bindDevice(businessId, subscriberId, mac);
                }
                // Buy-for-someone-else: the beneficiary's device binds on
                // their first RADIUS login instead.
            }

            // An account with no password and no PIN cannot sign in. Give it a
            // default PIN and SMS it with access instructions — this covers
            // fresh buy-for-someone-else beneficiaries and first-time buyers
            // alike (most first-time USSD buyers).
            if (!creditedHasPassword && !creditedHasPin && !creditedMsisdn.empty()) {
                try {
                    const std::string pin = randomDefaultPin();
                    co_await db->execSqlCoro(
                        "UPDATE magma_subscribers SET pin_hash=$2, pin_set_at=now(), "
                        "updated_at=now() WHERE id=$1",
                        subscriberId, bcrypt::generateHash(pin, 8));
                    const bool viaUssd = !intent["source"].isNull() &&
                                         lowerCopy(intent["source"].as<std::string>()) == "ussd";
                    const std::string how =
                        viaUssd ? "Dial *714# to access the network"
                                : "Visit " + MagmaSettings::instance().portalBaseUrl + " and sign in";
                    const std::string greeting =
                        creditedName.empty() ? "Welcome! " : "Welcome, " + creditedName + "! ";
                    co_await sms_.send(businessId, creditedMsisdn,
                                       greeting + "Your MagmaNet plan is ready. " + how +
                                           " with your phone number " + creditedMsisdn +
                                           " and PIN " + pin +
                                           ". Change the PIN after your first login.");
                } catch (const std::exception &e) {
                    LOG_ERROR << "[MagmaNet] default PIN onboarding error: " << e.what();
                }
            }

            if (rawCallback.isObject() && !rawCallback.empty()) {
                co_await db->execSqlCoro(
                    "UPDATE magma_transactions SET raw_callback=$2, provider_reference=COALESCE(NULLIF($3,''), provider_reference), "
                    "updated_at=now() WHERE id=$1", transactionId, toJsonString(rawCallback),
                    providerReference);
            }

            auto status = co_await getCheckoutStatus(intentId);
            Json::Value result = status.result;
            result["subscriptionId"] = subscriptionId;

            Json::Value smsPayload;
            smsPayload["subscription_id"] = subscriptionId;
            smsPayload["amount"] = amount;
            smsPayload["msisdn"] = intent["msisdn"].isNull() ? "" : intent["msisdn"].as<std::string>();
            co_await magma::enqueueOutbox("SMS_SEND", subscriptionId, smsPayload);

            // Integrating partner callback. Every MagmaNet record is now
            // settled (intent PROVISIONED, transaction SUCCESS, subscription
            // active), so this is the first point where the partner can be told
            // the truth. The URL was validated at checkout time; an intent
            // without one simply produces no callback.
            const std::string partnerCallbackUrl =
                intent["callback_url"].isNull() ? "" : intent["callback_url"].as<std::string>();
            if (!partnerCallbackUrl.empty()) {
                auto queued = co_await queuePartnerCallback(businessId, intentId,
                                                            partnerCallbackUrl);
                if (!queued.success) {
                    // The payment itself is settled; a failure to queue the
                    // partner callback is logged, not surfaced as a payment
                    // failure, so the buyer is never told their payment failed.
                    LOG_ERROR << "[MagmaNet] partner callback not queued for intent "
                              << intentId << ": " << queued.message;
                }
            }

            co_return okResponse("Payment confirmed and plan activated", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] completeCheckout error: " << e.what();
            co_return errorResponse("Unable to complete checkout");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::queuePartnerCallback(
        const std::string &businessId, const std::string &intentId,
        const std::string &callbackUrl) {
        try {
            auto db = app().getDbClient();
            // One query gathers everything the partner payload needs, and it
            // only matches settled checkouts: the callback must never describe a
            // payment that has not actually completed.
            auto rows = co_await db->execSqlCoro(
                "SELECT i.id, i.msisdn, i.callback_url, i.status AS intent_status, "
                "       t.amount, t.internal_reference, t.payer_msisdn, "
                "       COALESCE(t.provider_reference, '') AS provider_reference, "
                "       t.status AS tx_status, p.plan_code, z.zone_code, "
                "       to_char(t.paid_at AT TIME ZONE 'UTC', "
                "               'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') AS paid_at_iso "
                "FROM magma_checkout_intents i "
                "JOIN magma_transactions t ON t.id=i.transaction_id "
                "JOIN magma_data_plans p ON p.id=i.plan_id "
                "JOIN magma_zones z ON z.id=i.zone_id "
                "WHERE i.id=$1 AND ($2='' OR i.business_id::text=$2)", intentId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Checkout not found");
            }
            const auto &row = rows[0];
            if (row["tx_status"].as<std::string>() != "SUCCESS" ||
                row["intent_status"].as<std::string>() == "FAILED") {
                co_return errorResponse("The payment has not settled yet");
            }

            // A resend may point at a newly supplied URL; an automatic call uses
            // the URL already stamped on the intent. Either way it is validated
            // before an outbound request is ever made to it.
            std::string target = trimCopy(callbackUrl);
            if (target.empty()) {
                target = row["callback_url"].isNull()
                             ? ""
                             : trimCopy(row["callback_url"].as<std::string>());
            } else {
                std::string normalised, validationError;
                if (!magma::PartnerCallbackRules::validate(target, normalised,
                                                           validationError)) {
                    co_return errorResponse(validationError);
                }
                target = normalised;
            }
            if (target.empty()) {
                co_return errorResponse("No callbackUrl is configured for this checkout");
            }

            const std::string payerMsisdn =
                row["payer_msisdn"].isNull() ? "" : row["payer_msisdn"].as<std::string>();
            const std::string creditedMsisdn =
                row["msisdn"].isNull() ? "" : row["msisdn"].as<std::string>();

            dto::magma_net::PartnerPaymentCallback partnerCallback;
            partnerCallback.amount = std::stod(row["amount"].as<std::string>());
            partnerCallback.dataPlan =
                row["plan_code"].isNull() ? "" : row["plan_code"].as<std::string>();
            partnerCallback.zoneCode =
                row["zone_code"].isNull() ? "" : row["zone_code"].as<std::string>();
            partnerCallback.transactionReference =
                row["internal_reference"].isNull()
                    ? ""
                    : row["internal_reference"].as<std::string>();
            partnerCallback.paymentReference = row["provider_reference"].as<std::string>();
            partnerCallback.paidAt =
                row["paid_at_iso"].isNull() ? "" : row["paid_at_iso"].as<std::string>();
            partnerCallback.status = "SUCCESS";
            // The payer (whose wallet was charged), in local 0244/050 form: the
            // number the partner knows the customer by.
            partnerCallback.customerPhoneNo =
                PhoneNumberFormatter::formatPhoneNumberToLocal(payerMsisdn);
            // "if any": only when the plan was bought for someone else. On a
            // self-purchase the beneficiary is the payer, and repeating it would
            // make partners think every sale was a gift.
            if (!creditedMsisdn.empty() &&
                normaliseMsisdn(creditedMsisdn) != normaliseMsisdn(payerMsisdn)) {
                partnerCallback.beneficiaryPhoneNumber =
                    PhoneNumberFormatter::formatPhoneNumberToLocal(creditedMsisdn);
            }

            co_await db->execSqlCoro(
                "UPDATE magma_checkout_intents SET callback_url=$2, "
                "partner_callback_status='PENDING', partner_callback_last_error=NULL, "
                "updated_at=now() WHERE id=$1", intentId, target);

            // Stored with 15-digit precision so the persisted payload is the
            // readable money value (0.2), not 0.20000000000000001.
            co_await magma::enqueueOutbox("PARTNER_PAYMENT_CALLBACK", intentId,
                                          JsonUtils::compactNumberValue(partnerCallback.toJson()));

            // Deliver now instead of waiting for the ten-minute outbox tick: a
            // partner reconciling against their own records expects the callback
            // while the customer is still at the USSD prompt. The drain is
            // idempotent in the normal case (each event is marked DONE), and a
            // delivery that races the scheduled job can at worst repeat a
            // callback, which is why the payload carries TransactionReference
            // for the partner to de-duplicate on.
            if (auto plugin =
                    drogon::app().getPlugin<data_support::plugins::DataSupportServicePlugin>()) {
                co_await plugin->getMagmaNetService().flushOutbox();
            }

            Json::Value result;
            result["intentId"] = intentId;
            result["callbackUrl"] = target;
            result["payload"] = partnerCallback.toJson();
            co_return okResponse("Partner callback queued", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] queuePartnerCallback error: " << e.what();
            co_return errorResponse("Unable to queue the partner callback");
        }
    }

    Task<> MagmaBillingService::markPartnerCallback(const std::string &intentId,
                                                    bool delivered,
                                                    const std::string &error) {
        // Bookkeeping only: the outbox already retries the delivery, so a
        // failure to record the outcome must never surface as a job failure.
        try {
            auto db = app().getDbClient();
            if (delivered) {
                co_await db->execSqlCoro(
                    "UPDATE magma_checkout_intents SET partner_callback_status='DONE', "
                    "partner_callback_at=now(), partner_callback_attempts=partner_callback_attempts+1, "
                    "partner_callback_last_error=NULL, updated_at=now() WHERE id=$1",
                    intentId);
            } else {
                // 'DEAD' only comes from the outbox worker reporting exhausted
                // retries; the CHECK constraint accepts it for exactly that.
                const std::string status =
                    error == "outbox retries exhausted" ? "DEAD" : "PENDING";
                co_await db->execSqlCoro(
                    "UPDATE magma_checkout_intents SET partner_callback_status=$3, "
                    "partner_callback_attempts=partner_callback_attempts+1, "
                    "partner_callback_last_error=$2, updated_at=now() WHERE id=$1",
                    intentId, error.substr(0, 500), status);
            }
        } catch (const std::exception &e) {
            LOG_WARN << "[MagmaNet] partner callback bookkeeping failed for intent "
                     << intentId << ": " << e.what();
        }
        co_return;
    }

    Task<dto::BaseApiResponse> MagmaBillingService::loginClient(const std::string &intentId,
                                                                 const std::string &businessId) {
        try {
            auto intent = co_await loadIntent(intentId);
            if (intent.empty()) {
                co_return errorResponse("Checkout not found");
            }
            if (!businessId.empty() &&
                intent.get("business_id", "").asString() != businessId) {
                // Tenant mismatch: answer as if the intent did not exist.
                co_return errorResponse("Checkout not found");
            }
            if (intent.get("status", "").asString() != "PROVISIONED") {
                co_return errorResponse("Payment has not been confirmed yet");
            }
            if (intent["tunnel_ip"].isNull()) {
                co_return errorResponse("No online gateway for this zone");
            }

            auto db = app().getDbClient();
            // The credential that can log this device in belongs to the bundle in
            // force — a fresh purchase may be queued behind one already running.
            auto subscription = co_await db->execSqlCoro(
                "SELECT s.id, s.radius_username, s.radius_secret_ct, s.status "
                "FROM magma_subscriptions s JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE s.subscriber_id=$1 AND s.zone_id=$2 AND s.status='ACTIVE' "
                "  AND (s.expires_at IS NULL OR s.expires_at > now()) "
                "ORDER BY CASE WHEN p.plan_type='UNLIMITED' THEN 0 ELSE 1 END, s.created_at "
                "LIMIT 1",
                intent["subscriber_id"].as<std::string>(), intent["zone_id"].as<std::string>());
            if (subscription.empty()) {
                co_return errorResponse("No active subscription found");
            }

            RouterOsClient client(
                intent["rest_scheme"].isNull() ? "http" : intent["rest_scheme"].as<std::string>(),
                intent["tunnel_ip"].as<std::string>(),
                intent["rest_port"].isNull() ? 80 : intent["rest_port"].as<int>(),
                intent["api_username"].isNull() ? "" : intent["api_username"].as<std::string>(),
                magma::decryptSecret(intent["api_secret_ciphertext"].isNull()
                                         ? "" : intent["api_secret_ciphertext"].as<std::string>()),
                MagmaSettings::instance().routerOsTimeoutMs / 1000.0);

            const std::string mac = intent["mac_address"].as<std::string>();
            const std::string ip = intent["ip_address"].isNull() ? "" : intent["ip_address"].as<std::string>();

            const bool visible = co_await client.hostTableContains(mac, ip);
            if (!visible) {
                co_await db->execSqlCoro(
                    "UPDATE magma_checkout_intents SET login_attempts=login_attempts+1, updated_at=now() "
                    "WHERE id=$1", intentId);
                co_return errorResponse(
                    "This device is not visible on the network yet. Reconnect to the WiFi and try again.");
            }

            const std::string radiusSecret = magma::decryptSecret(
                subscription[0]["radius_secret_ct"].as<std::string>());
            const std::string username = subscription[0]["radius_username"].as<std::string>();

            auto login = co_await client.loginHotspotClient(ip, mac, username, radiusSecret);
            if (!login.ok) {
                co_return errorResponse("The gateway rejected the login: " + login.error);
            }

            Json::Value result;
            result["username"] = username;
            result["zone"] = intent["zone_code"];
            result["online"] = true;
            co_return okResponse("Client logged in", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] loginClient error: " << e.what();
            co_return errorResponse("Unable to log the client in");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::loginDevice(const std::string &businessId,
                                                                 const std::string &zoneId,
                                                                 const std::string &subscriptionId,
                                                                 const std::string &mac,
                                                                 const std::string &ip) {
        try {
            auto db = app().getDbClient();
            auto gateway = co_await db->execSqlCoro(
                "SELECT host(tunnel_ip) AS tunnel_ip, rest_scheme, rest_port, api_username, api_secret_ciphertext "
                "FROM magma_devices WHERE zone_id=$1 AND role='GATEWAY' "
                "ORDER BY (status='ONLINE') DESC NULLS LAST LIMIT 1", zoneId);
            if (gateway.empty() || gateway[0]["tunnel_ip"].isNull()) {
                co_return errorResponse("No online gateway for this zone");
            }

            auto sub = co_await db->execSqlCoro(
                "SELECT radius_username, radius_secret_ct, status FROM magma_subscriptions "
                "WHERE id=$1 AND business_id=$2", subscriptionId, businessId);
            if (sub.empty() || sub[0]["status"].as<std::string>() != "ACTIVE") {
                co_return errorResponse("Subscription is not active");
            }

            RouterOsClient client(
                gateway[0]["rest_scheme"].isNull() ? "http" : gateway[0]["rest_scheme"].as<std::string>(),
                gateway[0]["tunnel_ip"].as<std::string>(),
                gateway[0]["rest_port"].isNull() ? 80 : gateway[0]["rest_port"].as<int>(),
                gateway[0]["api_username"].isNull() ? "" : gateway[0]["api_username"].as<std::string>(),
                magma::decryptSecret(gateway[0]["api_secret_ciphertext"].isNull()
                                         ? "" : gateway[0]["api_secret_ciphertext"].as<std::string>()),
                MagmaSettings::instance().routerOsTimeoutMs / 1000.0);

            if (!(co_await client.hostTableContains(mac, ip))) {
                co_return errorResponse(
                    "This device is not visible on the network yet. Reconnect to the WiFi and try again.");
            }

            const std::string username = sub[0]["radius_username"].as<std::string>();
            const std::string secret = magma::decryptSecret(sub[0]["radius_secret_ct"].as<std::string>());
            auto login = co_await client.loginHotspotClient(ip, mac, username, secret);
            if (!login.ok) {
                co_return errorResponse("The gateway rejected the login: " + login.error);
            }

            Json::Value result;
            result["username"] = username;
            result["mac"] = mac;
            result["online"] = true;
            co_return okResponse("Client logged in", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] loginDevice error: " << e.what();
            co_return errorResponse("Unable to log the client in");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::handleProviderCallback(
        const std::string &provider, const Json::Value &payload) {
        try {
            std::string referenceValue;
            const char *referenceFields[] = {"clientReference", "ClientReference", "reference",
                                             "Reference", "Data"};
            for (const char *field : referenceFields) {
                const Json::Value candidate = payload.get(field, Json::Value());
                if (candidate.isString()) {
                    referenceValue = candidate.asString();
                    break;
                }
                if (candidate.isObject()) {
                    const Json::Value nested = candidate.get("ClientReference", Json::Value());
                    if (nested.isString()) {
                        referenceValue = nested.asString();
                        break;
                    }
                }
            }
            if (referenceValue.empty()) {
                co_return errorResponse("Callback has no reference");
            }

            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT t.*, i.id AS intent_id FROM magma_transactions t "
                "LEFT JOIN magma_checkout_intents i ON i.transaction_id=t.id "
                "WHERE t.internal_reference=$1 OR t.provider_reference=$1 "
                "ORDER BY t.created_at DESC LIMIT 1", referenceValue);
            if (rows.empty()) {
                co_return errorResponse("Unknown transaction reference");
            }

            const auto &tx = rows[0];
            const std::string transactionId = tx["id"].as<std::string>();
            const std::string businessId = tx["business_id"].as<std::string>();
            const std::string intentId = tx["intent_id"].isNull() ? "" : tx["intent_id"].as<std::string>();
            const std::string internalReference = tx["internal_reference"].as<std::string>();
            const std::string providerReference =
                tx["provider_reference"].isNull() ? internalReference : tx["provider_reference"].as<std::string>();
            const std::string paymentProvider = provider.empty()
                                                    ? (tx["provider"].isNull() ? "HUBTEL" : tx["provider"].as<std::string>())
                                                    : provider;

            if (tx["status"].as<std::string>() == "SUCCESS") {
                co_return okResponse("Transaction already processed", jsonRow(tx));
            }
            if (intentId.empty()) {
                co_return errorResponse("Transaction has no checkout intent");
            }

            auto verification = co_await payments_.verify(businessId, paymentProvider,
                                                          providerReference, internalReference);
            if (!verification.paid) {
                if (!verification.pending) {
                    co_await db->execSqlCoro(
                        "UPDATE magma_transactions SET status='FAILED', failure_reason=$2, "
                        "raw_callback=$3, updated_at=now() WHERE id=$1",
                        transactionId, verification.status, toJsonString(payload));
                }
                co_return errorResponse("Payment is not confirmed yet (" + verification.status + ")");
            }

            const double expected = std::stod(tx["amount"].as<std::string>());
            if (verification.amount > 0 && std::fabs(verification.amount - expected) > 0.5) {
                co_await db->execSqlCoro(
                    "INSERT INTO magma_alerts (business_id, alert_type, severity, message, payload) "
                    "VALUES ($1,'PAYMENT_MISMATCH','CRITICAL',$2,$3)",
                    businessId,
                    "Payment amount mismatch for transaction " + transactionId,
                    toJsonString(payload));
                co_return errorResponse("Payment amount does not match the expected amount");
            }

            co_return co_await completeCheckout(intentId, providerReference, payload);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] handleProviderCallback error: " << e.what();
            co_return errorResponse("Unable to process the payment callback");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::verifyPayment(const std::string &businessId,
                                                                  const std::string &transactionId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT t.*, i.id AS intent_id FROM magma_transactions t "
                "LEFT JOIN magma_checkout_intents i ON i.transaction_id=t.id "
                "WHERE t.id=$1 AND t.business_id=$2", transactionId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Transaction not found");
            }
            const auto &tx = rows[0];
            const std::string provider = tx["provider"].isNull() ? "HUBTEL" : tx["provider"].as<std::string>();
            const std::string providerReference =
                tx["provider_reference"].isNull() ? tx["internal_reference"].as<std::string>()
                                                  : tx["provider_reference"].as<std::string>();

            auto verification = co_await payments_.verify(
                businessId, provider, providerReference, tx["internal_reference"].as<std::string>());

            if (verification.paid && tx["status"].as<std::string>() != "SUCCESS") {
                const std::string intentId = tx["intent_id"].isNull() ? "" : tx["intent_id"].as<std::string>();
                if (!intentId.empty()) {
                    co_await completeCheckout(intentId, providerReference, Json::Value(Json::objectValue));
                }
            }

            Json::Value result;
            result["transaction"] = jsonRow(tx);
            result["verification"] = verification.raw;
            result["paid"] = verification.paid;
            result["status"] = verification.status;
            co_return okResponse("Payment verified", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] verifyPayment error: " << e.what();
            co_return errorResponse("Unable to verify payment");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::refundPayment(const std::string &businessId,
                                                                  const std::string &transactionId,
                                                                  const std::string &reason) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "UPDATE magma_transactions SET status='REVERSED', failure_reason=$3, updated_at=now() "
                "WHERE id=$1 AND business_id=$2 AND status='SUCCESS' RETURNING *",
                transactionId, businessId, reason);
            if (rows.empty()) {
                co_return errorResponse("Refundable transaction not found");
            }

            const std::string subscriptionId = rows[0]["subscription_id"].isNull()
                                                   ? ""
                                                   : rows[0]["subscription_id"].as<std::string>();
            if (!subscriptionId.empty()) {
                co_await db->execSqlCoro(
                    "UPDATE magma_subscriptions SET status='CANCELLED', ended_at=now(), updated_at=now() "
                    "WHERE id=$1", subscriptionId);
                co_await radius_.removeSubscription(businessId, subscriptionId);
            }

            co_await magma::auditLog(businessId, "STAFF", "", "PAYMENT_REFUNDED",
                                     "magma_transactions", transactionId,
                                     Json::Value(reason));

            Json::Value result = jsonRow(rows[0]);
            result["note"] = "Refund recorded and access revoked. Execute the actual reversal in the "
                             "Hubtel/Paystack dashboard if the provider does not auto-reverse.";
            co_return okResponse("Refund recorded", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] refundPayment error: " << e.what();
            co_return errorResponse("Unable to record refund");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::activateSubscription(
        const std::string &businessId, const std::string &subscriberId, const std::string &planId,
        const std::string &zoneId, const std::string &paymentReference) {
        const std::string subscriptionId = co_await createPaidSubscription(
            businessId, subscriberId, planId, zoneId, "", "", "", 0);
        if (subscriptionId.empty()) {
            co_return errorResponse("Unable to activate subscription");
        }
        Json::Value result;
        result["subscriptionId"] = subscriptionId;
        result["paymentReference"] = paymentReference;
        co_return okResponse("Subscription activated", result);
    }

    Task<dto::BaseApiResponse> MagmaBillingService::extendSubscription(
        const std::string &businessId, const std::string &subscriptionId,
        const std::string &planId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT subscriber_id, zone_id, plan_id FROM magma_subscriptions "
                "WHERE id=$1 AND business_id=$2", subscriptionId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Subscription not found");
            }
            const std::string targetPlan = planId.empty()
                                               ? rows[0]["plan_id"].as<std::string>()
                                               : planId;
            const std::string newSubscription = co_await createPaidSubscription(
                businessId, rows[0]["subscriber_id"].as<std::string>(), targetPlan,
                rows[0]["zone_id"].as<std::string>(), "", "", "", 0);

            if (newSubscription.empty()) {
                co_return errorResponse("Unable to extend subscription");
            }
            co_await db->execSqlCoro(
                "UPDATE magma_subscriptions SET parent_id=$2 WHERE id=$1",
                newSubscription, subscriptionId);

            Json::Value result;
            result["subscriptionId"] = newSubscription;
            result["parentSubscriptionId"] = subscriptionId;
            co_return okResponse("Subscription extended", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] extendSubscription error: " << e.what();
            co_return errorResponse("Unable to extend subscription");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::terminateSubscription(
        const std::string &businessId, const std::string &subscriptionId,
        const std::string &reason) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "UPDATE magma_subscriptions SET status='CANCELLED', ended_at=now(), updated_at=now() "
                "WHERE id=$1 AND business_id=$2 AND status IN ('ACTIVE','SUSPENDED','PENDING') "
                "RETURNING id, radius_username", subscriptionId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Active subscription not found");
            }
            co_await radius_.removeSubscription(businessId, subscriptionId);
            co_await magma::auditLog(businessId, "STAFF", "", "SUBSCRIPTION_TERMINATED",
                                     "magma_subscriptions", subscriptionId, Json::Value(reason));
            co_return okResponse("Subscription terminated", jsonRow(rows[0]));
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] terminateSubscription error: " << e.what();
            co_return errorResponse("Unable to terminate subscription");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::listSubscriptions(
        const std::string &businessId, int pageNo, int pageSize, const std::string &status,
        const std::string &subscriberId) {
        try {
            auto db = app().getDbClient();
            if (pageNo < 1) pageNo = 1;
            if (pageSize < 1 || pageSize > 200) pageSize = 50;
            const int offset = (pageNo - 1) * pageSize;

            auto rows = co_await db->execSqlCoro(
                "SELECT s.id, s.subscriber_id, sub.msisdn, sub.full_name, s.plan_id, "
                "p.name AS plan_name, p.plan_type, s.zone_id, z.zone_code, s.status, "
                "s.purchased_minutes, s.purchased_mb, s.used_seconds, s.used_mb, "
                "s.starts_at, s.expires_at, s.created_at "
                "FROM magma_subscriptions s "
                "JOIN magma_data_plans p ON p.id=s.plan_id "
                "JOIN magma_zones z ON z.id=s.zone_id "
                "JOIN magma_subscribers sub ON sub.id=s.subscriber_id "
                "WHERE s.business_id=$1 AND ($2='' OR s.status=$2) "
                "AND ($3='' OR s.subscriber_id::text=$3) "
                "ORDER BY s.created_at DESC LIMIT $4 OFFSET $5",
                businessId, status, subscriberId, sqlInt(pageSize), sqlInt(offset));

            auto total = co_await db->execSqlCoro(
                "SELECT COUNT(*) AS count FROM magma_subscriptions WHERE business_id=$1 "
                "AND ($2='' OR status=$2) AND ($3='' OR subscriber_id::text=$3)",
                businessId, status, subscriberId);

            Json::Value result;
            result["subscriptions"] = rowsToJson(rows);
            result["pageNo"] = pageNo;
            result["pageSize"] = pageSize;
            result["total"] = total.empty() ? 0 : total[0]["count"].as<int64_t>();
            co_return okResponse("Subscriptions", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] listSubscriptions error: " << e.what();
            co_return errorResponse("Unable to list subscriptions");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::getSubscription(
        const std::string &businessId, const std::string &subscriptionId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT s.*, p.name AS plan_name, p.plan_type, z.zone_code, sub.msisdn "
                "FROM magma_subscriptions s JOIN magma_data_plans p ON p.id=s.plan_id "
                "JOIN magma_zones z ON z.id=s.zone_id JOIN magma_subscribers sub ON sub.id=s.subscriber_id "
                "WHERE s.id=$1 AND s.business_id=$2", subscriptionId, businessId);
            if (rows.empty()) {
                co_return errorResponse("Subscription not found");
            }
            co_return okResponse("Subscription", jsonRow(rows[0]));
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] getSubscription error: " << e.what();
            co_return errorResponse("Unable to load subscription");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::listTransactions(
        const std::string &businessId, int pageNo, int pageSize, const std::string &status,
        const std::string &from, const std::string &to) {
        try {
            auto db = app().getDbClient();
            if (pageNo < 1) pageNo = 1;
            if (pageSize < 1 || pageSize > 200) pageSize = 50;

            auto rows = co_await db->execSqlCoro(
                "SELECT t.id, t.purpose, t.amount, t.transaction_fee, t.tax_amount, t.net_amount, "
                "t.currency, t.payment_method, "
                "t.provider, t.provider_reference, t.internal_reference, t.status, t.payer_msisdn, "
                "t.initiated_at, t.paid_at, sub.msisdn, z.zone_code, p.name AS plan_name "
                "FROM magma_transactions t "
                "LEFT JOIN magma_subscriptions s ON s.id=t.subscription_id "
                "LEFT JOIN magma_subscribers sub ON sub.id=t.subscriber_id "
                "LEFT JOIN magma_zones z ON z.id=s.zone_id "
                "LEFT JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE t.business_id=$1 AND ($2='' OR t.status=$2) "
                "AND t.created_at >= COALESCE(NULLIF($3,'')::timestamptz, now() - interval '90 days') "
                "AND t.created_at <= COALESCE(NULLIF($4,'')::timestamptz, now()) "
                "ORDER BY t.created_at DESC LIMIT $5 OFFSET $6",
                businessId, status, from, to, sqlInt(pageSize), sqlInt((pageNo - 1) * pageSize));

            auto total = co_await db->execSqlCoro(
                "SELECT COUNT(*) AS count FROM magma_transactions WHERE business_id=$1 "
                "AND ($2='' OR status=$2)", businessId, status);

            Json::Value result;
            result["transactions"] = rowsToJson(rows);
            result["pageNo"] = pageNo;
            result["pageSize"] = pageSize;
            result["total"] = total.empty() ? 0 : total[0]["count"].as<int64_t>();
            co_return okResponse("Transactions", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] listTransactions error: " << e.what();
            co_return errorResponse("Unable to list transactions");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::getRevenueSummary(
        const std::string &businessId, const std::string &from, const std::string &to) {
        try {
            auto db = app().getDbClient();
            auto totals = co_await db->execSqlCoro(
                "SELECT "
                "COALESCE(SUM(amount) FILTER (WHERE created_at >= date_trunc('day', now())),0) AS today, "
                "COALESCE(SUM(amount) FILTER (WHERE created_at >= date_trunc('month', now())),0) AS month, "
                "COUNT(*) FILTER (WHERE status='SUCCESS') AS successful, "
                "COUNT(*) FILTER (WHERE status='FAILED') AS failed, "
                "COALESCE(SUM(amount) FILTER (WHERE status='SUCCESS'),0) AS gross, "
                "COALESCE(SUM(transaction_fee) FILTER (WHERE status='SUCCESS'),0) AS transaction_fees, "
                "COALESCE(SUM(COALESCE(net_amount, amount - tax_amount - transaction_fee)) "
                "FILTER (WHERE status='SUCCESS'),0) AS net "
                "FROM magma_transactions WHERE business_id=$1 "
                "AND created_at >= COALESCE(NULLIF($2,'')::timestamptz, now() - interval '30 days') "
                "AND created_at <= COALESCE(NULLIF($3,'')::timestamptz, now())", businessId, from, to);

            auto byProvider = co_await db->execSqlCoro(
                "SELECT provider, COUNT(*) AS count, COALESCE(SUM(amount),0) AS total "
                "FROM magma_transactions WHERE business_id=$1 AND status='SUCCESS' "
                "AND created_at >= COALESCE(NULLIF($2,'')::timestamptz, now() - interval '30 days') "
                "GROUP BY provider ORDER BY total DESC", businessId, from);

            auto byZone = co_await db->execSqlCoro(
                "SELECT z.zone_code, COUNT(*) AS count, COALESCE(SUM(t.amount),0) AS total "
                "FROM magma_transactions t JOIN magma_subscriptions s ON s.id=t.subscription_id "
                "JOIN magma_zones z ON z.id=s.zone_id "
                "WHERE t.business_id=$1 AND t.status='SUCCESS' "
                "AND t.created_at >= COALESCE(NULLIF($2,'')::timestamptz, now() - interval '30 days') "
                "GROUP BY z.zone_code ORDER BY total DESC", businessId, from);

            auto daily = co_await db->execSqlCoro(
                "SELECT date_trunc('day', created_at)::date AS day, COUNT(*) AS count, "
                "COALESCE(SUM(amount),0) AS total FROM magma_transactions "
                "WHERE business_id=$1 AND status='SUCCESS' "
                "AND created_at >= COALESCE(NULLIF($2,'')::timestamptz, now() - interval '30 days') "
                "GROUP BY 1 ORDER BY 1", businessId, from);

            Json::Value result;
            result["totals"] = totals.empty() ? Json::Value(Json::objectValue) : jsonRow(totals[0]);
            result["by_provider"] = rowsToJson(byProvider);
            result["by_zone"] = rowsToJson(byZone);
            result["daily"] = rowsToJson(daily);
            co_return okResponse("Revenue summary", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] getRevenueSummary error: " << e.what();
            co_return errorResponse("Unable to build revenue summary");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::closeDailyTill(
        const std::string &businessId, const std::string &date) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT payment_method, provider, status, COUNT(*) AS count, "
                "COALESCE(SUM(amount),0) AS total "
                "FROM magma_transactions WHERE business_id=$1 "
                "AND created_at::date = COALESCE(NULLIF($2,'')::date, now()::date) "
                "GROUP BY payment_method, provider, status ORDER BY payment_method",
                businessId, date);

            auto vouchers = co_await db->execSqlCoro(
                "SELECT COUNT(*) AS count, COALESCE(SUM(price),0) AS total "
                "FROM magma_vouchers WHERE business_id=$1 AND sold_at IS NOT NULL "
                "AND sold_at::date = COALESCE(NULLIF($2,'')::date, now()::date)",
                businessId, date);

            Json::Value result;
            result["date"] = date.empty() ? "today" : date;
            result["by_method"] = rowsToJson(rows);
            result["vouchers"] = vouchers.empty() ? Json::Value(Json::objectValue) : jsonRow(vouchers[0]);
            co_return okResponse("Daily till", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] closeDailyTill error: " << e.what();
            co_return errorResponse("Unable to close the till");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::issueInvoices(const std::string &businessId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT s.id AS subscription_id, s.subscriber_id, sub.msisdn, p.price, p.name, "
                "p.tax_inclusive FROM magma_subscriptions s "
                "JOIN magma_subscribers sub ON sub.id=s.subscriber_id "
                "JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE s.business_id=$1 AND s.status='ACTIVE' AND sub.auth_type='PPPOE' "
                "AND NOT EXISTS (SELECT 1 FROM magma_invoices i WHERE i.subscriber_id=s.subscriber_id "
                "  AND i.period_start = date_trunc('month', now())::date)", businessId);

            int created = 0;
            for (const auto &row : rows) {
                const double price = std::stod(row["price"].as<std::string>());
                const bool inclusive = row["tax_inclusive"].as<bool>();
                const TaxSplit tax = splitTax(price, inclusive);

                const std::string invoiceId = newId();
                const std::string invoiceNumber =
                    "INV-" + HmacUtils::randomHex(4) + "-" + std::to_string(++created);

                co_await db->execSqlCoro(
                    "INSERT INTO magma_invoices (id, business_id, subscriber_id, subscription_id, "
                    "invoice_number, period_start, period_end, subtotal, tax_amount, total, status, "
                    "due_at, issued_at) VALUES ($1,$2,$3,$4,$5, date_trunc('month', now())::date, "
                    "(date_trunc('month', now()) + interval '1 month - 1 day')::date, $6,$7,$8,"
                    "'ISSUED', now() + interval '7 days', now())",
                    invoiceId, businessId, row["subscriber_id"].as<std::string>(),
                    row["subscription_id"].as<std::string>(), invoiceNumber,
                    tax.net, tax.tax, tax.total);

                Json::Value smsPayload;
                smsPayload["msisdn"] = row["msisdn"].isNull() ? "" : row["msisdn"].as<std::string>();
                std::ostringstream invoiceMessage;
                invoiceMessage << "MagmaNet invoice " << invoiceNumber << " for GHS "
                               << std::fixed << std::setprecision(2) << tax.total
                               << " is due in 7 days.";
                smsPayload["message"] = invoiceMessage.str();
                co_await magma::enqueueOutbox("SMS_RAW", invoiceId, smsPayload);
            }

            Json::Value result;
            result["invoices_created"] = created;
            co_return okResponse("Invoice run complete", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] issueInvoices error: " << e.what();
            co_return errorResponse("Invoice run failed");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::suspendOverdue(const std::string &businessId) {
        try {
            auto db = app().getDbClient();
            co_await db->execSqlCoro(
                "UPDATE magma_invoices SET status='OVERDUE' "
                "WHERE business_id=$1 AND status='ISSUED' AND due_at < now()::date", businessId);

            auto rows = co_await db->execSqlCoro(
                "SELECT DISTINCT s.id, s.subscriber_id, s.radius_username FROM magma_subscriptions s "
                "JOIN magma_invoices i ON i.subscriber_id=s.subscriber_id "
                "WHERE s.business_id=$1 AND i.status='OVERDUE' AND s.status='ACTIVE'", businessId);

            int suspended = 0;
            for (const auto &row : rows) {
                co_await db->execSqlCoro(
                    "UPDATE magma_subscriptions SET status='SUSPENDED', updated_at=now() WHERE id=$1",
                    row["id"].as<std::string>());
                co_await radius_.removeSubscription(businessId, row["id"].as<std::string>());
                ++suspended;
            }

            Json::Value result;
            result["suspended"] = suspended;
            co_return okResponse("Overdue sweep complete", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] suspendOverdue error: " << e.what();
            co_return errorResponse("Overdue sweep failed");
        }
    }

    Task<dto::BaseApiResponse> MagmaBillingService::reconcilePendingPayments(
        const std::string &businessId) {
        try {
            auto db = app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT t.id FROM magma_transactions t "
                "WHERE t.business_id=$1 AND t.status='PENDING' "
                "AND t.initiated_at < now() - interval '2 minutes' "
                "AND t.initiated_at > now() - interval '2 hours' LIMIT 100", businessId);

            int confirmed = 0;
            for (const auto &row : rows) {
                auto result = co_await verifyPayment(businessId, row["id"].as<std::string>());
                if (result.success) {
                    ++confirmed;
                }
            }

            Json::Value result;
            result["checked"] = static_cast<int64_t>(rows.size());
            result["confirmed"] = confirmed;
            co_return okResponse("Pending payments reconciled", result);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] reconcilePendingPayments error: " << e.what();
            co_return errorResponse("Unable to reconcile payments");
        }
    }

} // namespace data_support::services
