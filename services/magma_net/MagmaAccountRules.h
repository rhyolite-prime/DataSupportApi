//
// MagmaNet — account rules shared by billing, the RADIUS projection and the
// portal: which bundle is in force, how a queue advances, and what a password
// has to look like.
//
// Header-only on purpose. The services that need these rules (billing →
// projection, projection → next bundle) would otherwise include each other in a
// cycle; the rules themselves are pure SQL over the shared connection pool.
//

#ifndef DATASUPPORTAPI_MAGMAACCOUNTRULES_H
#define DATASUPPORTAPI_MAGMAACCOUNTRULES_H

#include <drogon/drogon.h>
#include <json/json.h>

#include <string>

#include "utils/DbUtils.h"

namespace data_support::services::magma {

    struct BundleInForce {
        bool valid = false;
        std::string subscriptionId;
        std::string planId;
        std::string planType;          // TIME | VOLUME | UNLIMITED
        std::string planName;
        int64_t remainingMb = 0;
        int64_t purchasedMb = 0;
        int64_t purchasedMinutes = 0;
        int64_t usedSeconds = 0;
        int64_t fairUseCapMb = 0;
        int downKbps = 0;
        int upKbps = 0;
        int deviceLimit = 1;
        int throttleDownKbps = 0;
        int throttleUpKbps = 0;
        bool throttled = false;
        bool unlimited = false;
        bool expiring = false;         // expires_at is set
        int64_t secondsToExpiry = 0;
    };

    /**
     * Password policy for self-service credentials.
     * Returns an empty string when acceptable, otherwise the reason to show.
     */
    inline std::string passwordProblem(const std::string &password) {
        if (password.size() < 8) {
            return "Password must be at least 8 characters";
        }
        if (password.size() > 64) {
            return "Password must be at most 64 characters";
        }
        bool hasLetter = false;
        bool hasDigit = false;
        for (char c : password) {
            if (c == ' ') {
                return "Password must not contain spaces";
            }
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) hasLetter = true;
            if (c >= '0' && c <= '9') hasDigit = true;
        }
        if (!hasLetter || !hasDigit) {
            return "Password must contain at least one letter and one digit";
        }
        return "";
    }

    /**
     * PIN policy for the quick portal credential.
     * Returns an empty string when acceptable, otherwise the reason to show.
     */
    inline std::string pinProblem(const std::string &pin) {
        if (pin.size() < 4 || pin.size() > 8) {
            return "PIN must be 4 to 8 digits";
        }
        for (char c : pin) {
            if (c < '0' || c > '9') {
                return "PIN must contain digits only";
            }
        }
        return "";
    }

    /**
     * The bundle currently in force for a subscriber.
     *
     * Policy: an ACTIVE unlimited package wins (volume bundles pause untouched);
     * otherwise the oldest ACTIVE bundle that still has something left (FIFO).
     */
    inline drogon::Task<BundleInForce> loadBundleInForce(const std::string &subscriberId) {
        BundleInForce bundle;
        try {
            auto db = drogon::app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT s.id, s.plan_id, s.expires_at, s.purchased_minutes, s.used_seconds, "
                "s.purchased_mb, COALESCE(s.remaining_mb,0) AS remaining_mb, s.throttled_at, "
                "p.plan_type, p.name AS plan_name, p.down_kbps, p.up_kbps, p.device_limit, "
                "COALESCE(p.fair_use_cap_mb,0) AS fair_use_cap_mb, "
                "COALESCE(p.throttle_down_kbps,0) AS throttle_down_kbps, "
                "COALESCE(p.throttle_up_kbps,0) AS throttle_up_kbps, "
                "GREATEST(0, EXTRACT(EPOCH FROM (s.expires_at - now()))::bigint) AS seconds_to_expiry "
                "FROM magma_subscriptions s JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE s.subscriber_id=$1 AND s.status='ACTIVE' "
                "  AND (s.expires_at IS NULL OR s.expires_at > now()) "
                "  AND (p.plan_type <> 'VOLUME' OR COALESCE(s.remaining_mb,0) > 0) "
                "ORDER BY CASE WHEN p.plan_type='UNLIMITED' THEN 0 ELSE 1 END, "
                "         s.created_at, s.queue_position "
                "LIMIT 1",
                subscriberId);
            if (rows.empty()) {
                co_return bundle;
            }
            const auto &row = rows[0];
            bundle.valid = true;
            bundle.subscriptionId = row["id"].as<std::string>();
            bundle.planId = row["plan_id"].as<std::string>();
            bundle.planType = row["plan_type"].as<std::string>();
            bundle.planName = row["plan_name"].isNull() ? row["plan_type"].as<std::string>()
                                                        : row["plan_name"].as<std::string>();
            bundle.remainingMb = row["remaining_mb"].as<int64_t>();
            bundle.purchasedMb = row["purchased_mb"].isNull() ? 0 : row["purchased_mb"].as<int64_t>();
            bundle.purchasedMinutes = row["purchased_minutes"].isNull()
                                          ? 0 : row["purchased_minutes"].as<int64_t>();
            bundle.usedSeconds = row["used_seconds"].isNull() ? 0 : row["used_seconds"].as<int64_t>();
            bundle.fairUseCapMb = row["fair_use_cap_mb"].as<int64_t>();
            bundle.downKbps = row["down_kbps"].isNull() ? 0 : row["down_kbps"].as<int>();
            bundle.upKbps = row["up_kbps"].isNull() ? 0 : row["up_kbps"].as<int>();
            bundle.deviceLimit = row["device_limit"].isNull() ? 1 : row["device_limit"].as<int>();
            bundle.throttleDownKbps = row["throttle_down_kbps"].as<int>();
            bundle.throttleUpKbps = row["throttle_up_kbps"].as<int>();
            bundle.throttled = !row["throttled_at"].isNull();
            bundle.unlimited = bundle.planType == "UNLIMITED";
            bundle.expiring = !row["expires_at"].isNull();
            bundle.secondsToExpiry = row["seconds_to_expiry"].isNull()
                                         ? 0 : row["seconds_to_expiry"].as<int64_t>();
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] loadBundleInForce error: " << e.what();
        }
        co_return bundle;
    }

    /** Remaining volume across all ACTIVE volume bundles (the shared pool). */
    inline drogon::Task<int64_t> totalRemainingMb(const std::string &subscriberId) {
        try {
            auto db = drogon::app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT COALESCE(SUM(s.remaining_mb),0)::bigint AS mb "
                "FROM magma_subscriptions s JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE s.subscriber_id=$1 AND s.status='ACTIVE' AND p.plan_type='VOLUME'",
                subscriberId);
            if (!rows.empty() && !rows[0]["mb"].isNull()) {
                co_return rows[0]["mb"].as<int64_t>();
            }
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] totalRemainingMb error: " << e.what();
        }
        co_return 0;
    }

    /**
     * Promote the oldest QUEUED bundle when nothing is in force.
     * Returns the subscription id that became ACTIVE, or "" when the queue is
     * empty or a bundle is still running.
     *
     * A queued bundle's clock starts when it is promoted, not when it was paid
     * for — otherwise a 30-day plan bought in January would expire while waiting
     * behind a 2 GB bundle.
     */
    inline drogon::Task<std::string> activateNextBundle(const std::string &businessId,
                                                        const std::string &subscriberId) {
        try {
            auto db = drogon::app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "WITH next AS ("
                "  SELECT s.id FROM magma_subscriptions s "
                "   WHERE s.subscriber_id=$1 AND s.business_id=$2 AND s.status='QUEUED' "
                "     AND NOT EXISTS (SELECT 1 FROM magma_subscriptions a "
                "                      WHERE a.subscriber_id=$1 AND a.status='ACTIVE' "
                "                        AND (a.expires_at IS NULL OR a.expires_at > now())) "
                "   ORDER BY s.queue_position, s.created_at LIMIT 1"
                ") "
                "UPDATE magma_subscriptions s SET "
                "  status='ACTIVE', "
                "  starts_at=COALESCE(s.starts_at, now()), "
                "  activated_at=COALESCE(s.activated_at, now()), "
                "  expires_at=CASE WHEN s.expires_at IS NULL THEN NULL "
                "                  WHEN s.expires_at <= now() "
                "                    THEN now() + (GREATEST(COALESCE(p.validity_days,1),1) * interval '1 day') "
                "                  ELSE s.expires_at END, "
                "  updated_at=now() "
                "FROM magma_data_plans p, next "
                "WHERE p.id=s.plan_id AND s.id=next.id "
                "RETURNING s.id",
                subscriberId, businessId);
            if (!rows.empty()) {
                co_return rows[0]["id"].as<std::string>();
            }
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] activateNextBundle error: " << e.what();
        }
        co_return std::string();
    }

    /** Bundles with their live balances, newest policy first. */
    inline drogon::Task<Json::Value> listAccountBundles(const std::string &businessId,
                                                        const std::string &subscriberId) {
        Json::Value bundles(Json::arrayValue);
        try {
            auto db = drogon::app().getDbClient();
            auto rows = co_await db->execSqlCoro(
                "SELECT s.id, s.status, s.plan_id, p.plan_code, p.name AS plan_name, p.plan_type, "
                "p.down_kbps, p.up_kbps, p.device_limit, p.validity_days, p.price, "
                "s.purchased_mb, s.remaining_mb, s.purchased_minutes, s.used_mb, s.used_seconds, "
                "s.starts_at, s.expires_at, s.throttled_at, s.queue_position, s.created_at "
                "FROM magma_subscriptions s JOIN magma_data_plans p ON p.id=s.plan_id "
                "WHERE s.business_id=$1 AND s.subscriber_id=$2 "
                "  AND s.status <> 'CANCELLED' "
                "ORDER BY CASE s.status WHEN 'ACTIVE' THEN 0 WHEN 'QUEUED' THEN 1 ELSE 2 END, "
                "         s.queue_position, s.created_at DESC",
                businessId, subscriberId);
            bundles = data_support::utils::rowsToJson(rows);
        } catch (const std::exception &e) {
            LOG_ERROR << "[MagmaNet] listAccountBundles error: " << e.what();
        }
        co_return bundles;
    }

} // namespace data_support::services::magma

#endif //DATASUPPORTAPI_MAGMAACCOUNTRULES_H
