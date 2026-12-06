//
// MagmaNet — rules behind the portal's active-plan list.
//
// The captive portal does not show the whole admin catalogue: a plan appears
// here only when it is enabled (is_active) *and* published (is_public), so the
// internal and staff-only rows never leak to a subscriber's screen. The list
// is filterable by plan type; the vocabulary, the SQL form of the filter and
// the outgoing row shape all live in this header so the service and the unit
// tests cannot drift apart.
//
// Header-only and JSON-only (no drogon ORM) so the tests compile it without a
// database or a running framework.
//

#ifndef DATASUPPORTAPI_MAGMAPORTALPLANRULES_H
#define DATASUPPORTAPI_MAGMAPORTALPLANRULES_H

#include <json/json.h>

#include <string>
#include <vector>

#include "dto/magma_net/PortalPlanDto.h"
#include "utils/QueryUtils.h"

namespace data_support::services::magma {

    class PortalPlanRules {
    public:
        /** Every plan_type the schema allows (magma_plans_type_chk). */
        static std::vector<std::string> planTypes() {
            return {"TIME", "VOLUME", "UNLIMITED"};
        }

        /**
         * A plan is on the portal when it is both enabled and published:
         * `is_active` alone would expose staff-only promotions, `is_public`
         * alone would expose deactivated ones.
         */
        static bool isListed(bool isActive, bool isPublic) {
            return isActive && isPublic;
        }

        /**
         * Parse the `?planType=` filter: "VOLUME", "unlimited" or
         * "VOLUME,UNLIMITED" (any case, spaces tolerated). Empty means every
         * type. A value outside the schema vocabulary fails with a message
         * naming the allowed values, so the endpoint can answer 400 instead of
         * quietly returning the unfiltered list.
         */
        static bool parsePlanTypeFilter(const std::string &raw,
                                        std::vector<std::string> &types,
                                        std::string &error) {
            return utils::QueryUtils::parseCsvEnum(raw, planTypes(), types, error, "planType");
        }

        /**
         * The filter as it travels to PostgreSQL: "VOLUME,UNLIMITED", or ""
         * for "all types". The query reads it with
         * `($n::text = '' OR p.plan_type = ANY(string_to_array($n::text, ',')::text[]))`.
         */
        static std::string planTypeFilterSql(const std::vector<std::string> &types) {
            return utils::QueryUtils::joinCsv(types);
        }

        /**
         * One portal row from database values: exactly the five fields the
         * portal renders and purchases with. `price` arrives as NUMERIC text
         * ("8.00") and is emitted as a JSON number so clients can format or
         * total it; an unparseable value becomes 0 rather than throwing.
         */
        static dto::magma_net::PortalPlanDto plan(const std::string &id,
                                                  const std::string &name,
                                                  const std::string &planCode,
                                                  const std::string &planType,
                                                  const std::string &priceText) {
            dto::magma_net::PortalPlanDto plan;
            plan.id = id;
            plan.name = name;
            plan.planCode = planCode;
            plan.planType = planType;
            plan.price = priceOf(priceText);
            return plan;
        }

        /** NUMERIC text -> double; anything that is not a whole number is 0. */
        static double priceOf(const std::string &text) {
            if (text.empty()) {
                return 0.0;
            }
            try {
                size_t consumed = 0;
                const double value = std::stod(text, &consumed);
                return consumed == text.size() ? value : 0.0;
            } catch (...) {
                return 0.0;
            }
        }
    };

} // namespace data_support::services::magma

#endif //DATASUPPORTAPI_MAGMAPORTALPLANRULES_H
