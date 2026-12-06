//
// MagmaNet — support tickets, work orders, staff and the outbox worker.
//

#ifndef DATASUPPORTAPI_MAGMAOPSSERVICE_H
#define DATASUPPORTAPI_MAGMAOPSSERVICE_H

#include <drogon/drogon.h>
#include <json/json.h>

#include "dto/BaseApiResponse.h"

namespace data_support::services {

    class MagmaRadiusService;
    class MagmaSmsService;
    class MagmaBillingService;

    class MagmaOpsService {
    public:
        MagmaOpsService(MagmaRadiusService &radius, MagmaSmsService &sms,
                        MagmaBillingService &billing);

        drogon::Task<dto::BaseApiResponse> listTickets(const std::string &businessId,
                                                       const std::string &status,
                                                       int pageNo, int pageSize);
        drogon::Task<dto::BaseApiResponse> getTicket(const std::string &businessId,
                                                     const std::string &ticketId);
        drogon::Task<dto::BaseApiResponse> createTicket(const std::string &businessId,
                                                        const Json::Value &body);
        drogon::Task<dto::BaseApiResponse> addTicketMessage(const std::string &businessId,
                                                            const std::string &ticketId,
                                                            const Json::Value &body);
        drogon::Task<dto::BaseApiResponse> updateTicket(const std::string &businessId,
                                                        const std::string &ticketId,
                                                        const Json::Value &body);

        drogon::Task<dto::BaseApiResponse> listWorkOrders(const std::string &businessId,
                                                          const std::string &status,
                                                          int pageNo, int pageSize);
        drogon::Task<dto::BaseApiResponse> createWorkOrder(const std::string &businessId,
                                                           const Json::Value &body);
        drogon::Task<dto::BaseApiResponse> updateWorkOrder(const std::string &businessId,
                                                           const std::string &workOrderId,
                                                           const Json::Value &body);

        drogon::Task<dto::BaseApiResponse> listStaff(const std::string &businessId);
        drogon::Task<dto::BaseApiResponse> createStaff(const std::string &businessId,
                                                       const Json::Value &body);
        drogon::Task<dto::BaseApiResponse> staffLogin(const std::string &businessId,
                                                      const Json::Value &body);

        /**
         * Process up to `limit` due outbox events. `onlyEventType` restricts the
         * run to one event type (empty = every type), which lets a request path
         * flush just its own urgent work instead of sending unrelated SMS.
         */
        drogon::Task<dto::BaseApiResponse> drainOutbox(int limit,
                                                       const std::string &onlyEventType = "");
        drogon::Task<dto::BaseApiResponse> retryOutbox(const std::string &outboxId);
        drogon::Task<dto::BaseApiResponse> listAuditLog(const std::string &businessId,
                                                        int pageNo, int pageSize);

    private:
        drogon::Task<bool> processOutboxEvent(const std::string &eventType,
                                              const std::string &aggregateId,
                                              const Json::Value &payload);
        /**
         * POST a settled payment result to an integrating partner's callbackUrl.
         * `aggregateId` is the checkout intent id; the URL lives on that row.
         * Returns false on a transport/HTTP failure so the outbox retries it.
         */
        drogon::Task<bool> deliverPartnerCallback(const std::string &intentId,
                                                  const Json::Value &payload);
        MagmaRadiusService &radius_;
        MagmaSmsService &sms_;
        MagmaBillingService &billing_;
    };

} // namespace data_support::services

#endif //DATASUPPORTAPI_MAGMAOPSSERVICE_H
