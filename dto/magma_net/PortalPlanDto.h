//
// MagmaNet — one row of the captive portal's active-plan list.
//
// The portal selects a plan by `id` and displays name, code, type and price;
// the rest of the catalogue (speeds, caps, commission, zone scope) stays
// server-side on the admin endpoints. Keep this DTO to those five fields: it
// doubles as the wire contract the portal front-end codes against.
//

#ifndef DATASUPPORTAPI_MAGMAPORTALPLANDTO_H
#define DATASUPPORTAPI_MAGMAPORTALPLANDTO_H

#include <json/json.h>

#include <string>

namespace data_support::dto::magma_net {

    struct PortalPlanDto {
        std::string id;
        std::string name;
        std::string planCode;
        std::string planType;   // TIME | VOLUME | UNLIMITED
        double price = 0;       // GHS, tax inclusive (NUMERIC(12,2))

        Json::Value toJson() const {
            Json::Value plan(Json::objectValue);
            plan["id"] = id;
            plan["name"] = name;
            plan["planCode"] = planCode;
            plan["planType"] = planType;
            plan["price"] = price;
            return plan;
        }
    };

} // namespace data_support::dto::magma_net

#endif //DATASUPPORTAPI_MAGMAPORTALPLANDTO_H
