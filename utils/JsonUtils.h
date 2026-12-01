//
// Created by Emmanuel Addo-Odame on 23/07/2026.
//

#ifndef DATASUPPORTAPI_JSONUTILS_H
#define DATASUPPORTAPI_JSONUTILS_H

#include <json/json.h>
#include <string>
#include <cctype>

namespace data_support::utils {

class JsonUtils {
public:
    /**
     * snake_case -> camelCase. A leading underscore is dropped without
     * capitalising the first character ("_id" -> "id", not "Id"), and repeated
     * underscores behave like one.
     */
    static std::string toCamelCase(const std::string& snakeCaseStr) {
        std::string camelKey;
        camelKey.reserve(snakeCaseStr.size());
        bool nextUpper = false;
        for (char c : snakeCaseStr) {
            if (c == '_') {
                nextUpper = !camelKey.empty();
            } else {
                if (nextUpper) {
                    camelKey += static_cast<char>(std::toupper(c));
                    nextUpper = false;
                } else {
                    camelKey += c;
                }
            }
        }
        return camelKey;
    }

    /**
     * Recursively camelCase every object key, including nested objects and
     * objects inside arrays.
     *
     * Only keys are renamed. Values that are strings stay byte-for-byte as they
     * are, which matters for the columns that hold JSON *text* (provider
     * callbacks, plan snapshots, outbox payloads): they are emitted as strings,
     * not as parsed objects, so their provider-side key names survive.
     */
    static Json::Value convertKeysToCamelCaseDeep(const Json::Value& json) {
        if (json.isObject()) {
            Json::Value camelJson(Json::objectValue);
            for (auto const& key : json.getMemberNames()) {
                camelJson[toCamelCase(key)] = convertKeysToCamelCaseDeep(json[key]);
            }
            return camelJson;
        }
        if (json.isArray()) {
            Json::Value camelArray(Json::arrayValue);
            for (auto const& item : json) {
                camelArray.append(convertKeysToCamelCaseDeep(item));
            }
            return camelArray;
        }
        return json;
    }

    static Json::Value convertKeysToCamelCase(const Json::Value& json) {
        if (!json.isObject()) {
            return json;
        }
        
        Json::Value camelJson;
        for (auto const& id : json.getMemberNames()) {
            camelJson[toCamelCase(id)] = json[id];
        }
        return camelJson;
    }
};

} // namespace data_support::utils

#endif //DATASUPPORTAPI_JSONUTILS_H
