//
// MagmaNet — payment fee calculations.
//
#ifndef DATASUPPORTAPI_MAGMAFEERULES_H
#define DATASUPPORTAPI_MAGMAFEERULES_H

#include <cmath>
#include <string>

#include <json/json.h>

namespace data_support::services::magma {

    struct TransactionFeeSplit {
        double percentage = 0.0;
        double fee = 0.0;
        double net = 0.0;
    };

    /**
     * Calculate the configured Hubtel fee against the amount charged to the
     * customer. `netBeforeFees` is the amount after tax; resulting `net` is
     * revenue after both tax and provider fees. A missing fee setting means 0.
     */
    inline bool calculateTransactionFee(const Json::Value &businessConfig,
                                        double grossAmount,
                                        double netBeforeFees,
                                        TransactionFeeSplit &split) {
        const Json::Value &hubtel = businessConfig["HubtelPaymentApi"];
        const Json::Value &configuredPercentage = hubtel["FeesInPercentage"];
        double percentage = 0.0;
        if (!configuredPercentage.isNull()) {
            if (!configuredPercentage.isNumeric()) {
                return false;
            }
            percentage = configuredPercentage.asDouble();
            if (!std::isfinite(percentage) || percentage < 0.0 || percentage > 100.0) {
                return false;
            }
        }

        if (!std::isfinite(grossAmount) || !std::isfinite(netBeforeFees) ||
            grossAmount < 0.0) {
            return false;
        }

        split.percentage = percentage;
        // Round to the currency's minor unit (pesewa) before persistence.
        split.fee = std::round(grossAmount * percentage) / 100.0;
        split.net = std::round((netBeforeFees - split.fee) * 100.0) / 100.0;
        return true;
    }

} // namespace data_support::services::magma

#endif // DATASUPPORTAPI_MAGMAFEERULES_H
