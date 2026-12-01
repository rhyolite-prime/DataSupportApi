//
// MagmaNet — pure helpers for HTTP paths and route ids.
//
// Kept free of drogon/JSON includes so the unit tests can compile them without
// a database or a running framework.
//

#ifndef DATASUPPORTAPI_PATHUTILS_H
#define DATASUPPORTAPI_PATHUTILS_H

#include <algorithm>
#include <cctype>
#include <string>

namespace data_support::utils {

    /**
     * Normalise a request path before routing.
     *
     * Drogon compiles a "{1}" route parameter into "([^/]*)" -- zero or more
     * characters (HttpControllersRouter.cc) -- so "/admin/subscriptions/" also
     * matches "subscriptions/{1}" and the handler receives an empty id, which
     * then reaches PostgreSQL and fails the uuid cast. Collapsing repeated
     * slashes and dropping a trailing one makes "/x/" the same resource as "/x",
     * which is what clients (and the HTTP spec's equivalence of the two forms)
     * expect, and leaves no way for a route parameter to be empty.
     */
    inline std::string normaliseRequestPath(const std::string &path) {
        std::string normalised;
        normalised.reserve(path.size());
        for (const char c : path) {
            if (c == '/' && !normalised.empty() && normalised.back() == '/') {
                continue;
            }
            normalised.push_back(c);
        }
        if (normalised.size() > 1 && normalised.back() == '/') {
            normalised.pop_back();
        }
        return normalised;
    }

    /** True for a canonical 8-4-4-4-12 hexadecimal UUID. */
    inline bool isUuid(const std::string &value) {
        if (value.size() != 36) {
            return false;
        }
        for (size_t i = 0; i < value.size(); ++i) {
            const char c = value[i];
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (c != '-') {
                    return false;
                }
            } else if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
                return false;
            }
        }
        return true;
    }

    /** True for a non-empty run of decimal digits (BIGSERIAL ids). */
    inline bool isDigits(const std::string &value) {
        return !value.empty() &&
               std::all_of(value.begin(), value.end(), [](unsigned char c) {
                   return std::isdigit(c) != 0;
               });
    }

} // namespace data_support::utils

#endif //DATASUPPORTAPI_PATHUTILS_H
