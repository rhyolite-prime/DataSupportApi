//
// Created by Emmanuel Addo-Odame on 23/07/2026.
//

#ifndef DATASUPPORTAPI_JSONUTILS_H
#define DATASUPPORTAPI_JSONUTILS_H

#include <json/json.h>
#include <string>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <memory>

namespace data_support::utils {

class JsonUtils {
public:
    /**
     * Render a money value as the decimal it was meant to be.
     *
     * jsoncpp writes a double at 17 significant digits, so 0.2 serialises as
     * 0.20000000000000001 and 0.1 as 0.10000000000000001. Values that leave the
     * system for a third party (partner callbacks) are compared as money, so
     * they are rounded to two places and stripped of their trailing zeros:
     * 0.2 -> "0.2", 12.50 -> "12.5", 5.00 -> "5". Always returns parseable
     * text; never empty.
     */
    static std::string moneyText(double amount) {
        if (!std::isfinite(amount)) {
            return "0";
        }
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.2f", amount);
        std::string text(buffer);
        if (text.find('.') != std::string::npos) {
            while (!text.empty() && text.back() == '0') {
                text.pop_back();
            }
            if (!text.empty() && text.back() == '.') {
                text.pop_back();
            }
        }
        return text.empty() ? "0" : text;
    }

    /**
     * Compact JSON for values that leave the system (partner callbacks).
     *
     * jsoncpp's default writer prints doubles at 17 significant digits, so a
     * money value that was carefully rounded to 0.2 goes out as
     * 0.20000000000000001. 15 significant digits is enough to round-trip every
     * decimal this system stores (NUMERIC(12,2)) while printing 0.2 as "0.2".
     */
    static std::string writeCompact(const Json::Value &value, int precision = 15) {
        Json::StreamWriterBuilder builder;
        builder["indentation"] = "";
        builder["precision"] = precision;
        return Json::writeString(builder, value);
    }

    /**
     * Re-read a value through the compact writer so its doubles are stored at
     * 15 significant digits instead of 17. Use before persisting a payload that
     * a partner will later receive verbatim (the outbox JSONB column keeps the
     * digits it was given, so the noise would otherwise be frozen in).
     */
    static Json::Value compactNumberValue(const Json::Value &value) {
        const std::string text = writeCompact(value);
        Json::Value parsed;
        Json::CharReaderBuilder builder;
        std::string errors;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        if (reader->parse(text.c_str(), text.c_str() + text.size(), &parsed, &errors)) {
            return parsed;
        }
        return value;
    }

    /** The same value as a JSON number (not a string), ready to put on the wire. */
    static Json::Value moneyNumber(double amount) {
        const std::string text = moneyText(amount);
        Json::Value number;
        Json::CharReaderBuilder builder;
        std::string errors;
        std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
        if (reader->parse(text.c_str(), text.c_str() + text.size(), &number, &errors) &&
            number.isNumeric()) {
            return number;
        }
        return Json::Value(amount);
    }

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
