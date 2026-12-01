//
// MagmaNet — pure helpers for list-endpoint query parameters.
//
// Kept free of drogon/JSON includes so the unit tests can compile them without
// a database or a running framework.
//

#ifndef DATASUPPORTAPI_QUERYUTILS_H
#define DATASUPPORTAPI_QUERYUTILS_H

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace data_support::utils {

    class QueryUtils {
    public:
        /**
         * Parse a comma separated filter into the canonical members of a fixed
         * vocabulary: "volume, unlimited" -> {"VOLUME", "UNLIMITED"}.
         *
         * Every token is trimmed and upper-cased, so clients may send any case
         * or spacing ("planType=volume", "planType=VOLUME, UNLIMITED"). Tokens
         * that are not in `allowed` make the call fail with a message naming the
         * field, so the endpoint can answer 400 rather than quietly returning
         * everything -- a filter that silently does nothing is worse than an
         * error. Duplicates collapse and order is preserved.
         *
         * An empty `raw` is not an error: `values` comes back empty, which the
         * callers read as "no filter".
         */
        static bool parseCsvEnum(const std::string &raw,
                                 const std::vector<std::string> &allowed,
                                 std::vector<std::string> &values,
                                 std::string &error,
                                 const std::string &fieldName = "filter") {
            values.clear();
            if (trimmed(raw).empty()) return true;

            size_t start = 0;
            while (start <= raw.size()) {
                size_t comma = raw.find(',', start);
                if (comma == std::string::npos) comma = raw.size();
                const std::string token = trimmed(raw.substr(start, comma - start));
                if (!token.empty()) {
                    const std::string canonical = upperCopy(token);
                    if (std::find(allowed.begin(), allowed.end(), canonical) == allowed.end()) {
                        error = fieldName + " must be " + alternativesOf(allowed) +
                                " (comma separated for more than one)";
                        values.clear();
                        return false;
                    }
                    if (std::find(values.begin(), values.end(), canonical) == values.end()) {
                        values.push_back(canonical);
                    }
                }
                start = comma + 1;
            }
            return true;
        }

        /** "VOLUME,UNLIMITED" -- the shape parseCsvEnum produces, ready for SQL. */
        static std::string joinCsv(const std::vector<std::string> &values) {
            std::string joined;
            for (const auto &value : values) {
                if (!joined.empty()) joined.push_back(',');
                joined += value;
            }
            return joined;
        }

        /** "TIME, VOLUME or UNLIMITED" -- for error messages. */
        static std::string alternativesOf(const std::vector<std::string> &allowed) {
            std::string text;
            for (size_t i = 0; i < allowed.size(); ++i) {
                if (i > 0) text += (i + 1 == allowed.size()) ? " or " : ", ";
                text += allowed[i];
            }
            return text;
        }

    private:
        static std::string trimmed(const std::string &value) {
            size_t first = 0;
            while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) ++first;
            size_t last = value.size();
            while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) --last;
            return value.substr(first, last - first);
        }

        static std::string upperCopy(const std::string &value) {
            std::string upper;
            upper.reserve(value.size());
            for (const char c : value) {
                upper.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
            }
            return upper;
        }
    };

} // namespace data_support::utils

#endif //DATASUPPORTAPI_QUERYUTILS_H
