//
// MagmaNet — plan catalogue and availability.
//

#ifndef DATASUPPORTAPI_MAGMAPLANSERVICE_H
#define DATASUPPORTAPI_MAGMAPLANSERVICE_H

#include <drogon/drogon.h>

#include "dto/BaseApiResponse.h"
#include "dto/magma_net/DataPlanDto.h"

namespace data_support::services {

    class MagmaPlanService {
    public:
        drogon::Task<dto::BaseApiResponse> createDataPlan(const std::string &businessId,
                                                          const dto::magma_net::DataPlanDto &dto);
        drogon::Task<dto::BaseApiResponse> updateDataPlan(const std::string &businessId,
                                                          const std::string &planId,
                                                          const dto::magma_net::DataPlanDto &dto);
        drogon::Task<dto::BaseApiResponse> deactivateDataPlan(const std::string &businessId,
                                                              const std::string &planId);
        // planTypes: optional comma separated plan_type filter ("VOLUME",
        // "UNLIMITED", "VOLUME,UNLIMITED", any case). Empty means "all types";
        // an unknown type is answered as a 400 rather than ignored.
        drogon::Task<dto::BaseApiResponse> listDataPlans(const std::string &businessId,
                                                         bool includeInactive,
                                                         const std::string &planTypes = "");
        drogon::Task<dto::BaseApiResponse> getPublicPlansForZone(const std::string &zoneCode,
                                                                 const std::string &businessId);
        // The portal's active-plan list: {id, name, planCode, planType, price}
        // for plans that are both is_active and is_public, optionally scoped to
        // a zone (empty zoneCode == the tenant's whole catalogue). `planTypes`
        // is the raw ?planType= value: comma separated, any case, empty for
        // all types ("VOLUME", "UNLIMITED", "VOLUME,UNLIMITED", "TIME").
        drogon::Task<dto::BaseApiResponse> listActivePortalPlans(const std::string &businessId,
                                                                 const std::string &zoneCode,
                                                                 const std::string &planTypes);
        drogon::Task<dto::BaseApiResponse> getPlanAvailability(const std::string &businessId,
                                                               const std::string &planId);
        drogon::Task<dto::BaseApiResponse> simulatePlanChange(const std::string &businessId,
                                                              const std::string &planId,
                                                              const dto::magma_net::DataPlanDto &dto);
    };

} // namespace data_support::services

#endif //DATASUPPORTAPI_MAGMAPLANSERVICE_H
