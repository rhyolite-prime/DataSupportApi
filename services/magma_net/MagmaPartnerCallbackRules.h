//
// MagmaNet — partner callback URL policy.
//
// An integrating ISP can pass `callbackUrl` on the checkout request. MagmaNet
// then posts a payment result to that URL once the provider's callback has been
// verified and all internal records are settled.
//
// The URL is supplied by a third party and is used to make an outbound request
// from inside our network, so it is validated before it is stored: only http(s)
// to a real host, no whitespace/control characters, no credentials, no
// loopback/private/link-local targets. Keeping the rules here (rather than
// inline in the billing service) makes them unit-testable without a database.
//

#ifndef DATASUPPORTAPI_MAGMAPARTNERCALLBACKRULES_H
#define DATASUPPORTAPI_MAGMAPARTNERCALLBACKRULES_H

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace data_support::services::magma {

    class PartnerCallbackRules {
    public:
        // Longest URL we accept. Comfortably above real partner endpoints and
        // far below anything that could bloat the intent row.
        static constexpr std::size_t kMaxUrlLength = 2048;

        /** Trim surrounding whitespace; empty in -> empty out. */
        static std::string normalise(const std::string &raw) {
            const auto begin = raw.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) {
                return "";
            }
            const auto end = raw.find_last_not_of(" \t\r\n");
            return raw.substr(begin, end - begin + 1);
        }

        /**
         * Validate a partner callback URL.
         *
         * Returns true and sets `normalised` when the URL is acceptable.
         * Returns false and sets `error` to a message suitable for a 400 body
         * otherwise. An empty input is *not* validated here — the caller
         * decides that "no callback requested" is legal.
         */
        static bool validate(const std::string &raw, std::string &normalised, std::string &error) {
            normalised.clear();
            error.clear();

            const std::string url = normalise(raw);
            if (url.empty()) {
                error = "callbackUrl must not be blank";
                return false;
            }
            if (url.size() > kMaxUrlLength) {
                error = "callbackUrl is too long";
                return false;
            }
            // Whitespace or control characters inside a URL mean it was either
            // pasted badly or is trying to smuggle a second header/line.
            for (unsigned char c : url) {
                if (c <= 0x20 || c == 0x7f) {
                    error = "callbackUrl must not contain spaces or control characters";
                    return false;
                }
            }

            std::string rest;
            if (url.rfind("https://", 0) == 0) {
                rest = url.substr(8);
            } else if (url.rfind("http://", 0) == 0) {
                rest = url.substr(7);
            } else {
                error = "callbackUrl must start with http:// or https://";
                return false;
            }

            // Authority ends at the first '/', '?' or '#'.
            const std::size_t authorityEnd = rest.find_first_of("/?#");
            const std::string authority = rest.substr(0, authorityEnd);
            if (authority.empty()) {
                error = "callbackUrl must include a host";
                return false;
            }
            // Credentials in the URL would end up in logs and the outbox row.
            if (authority.find('@') != std::string::npos) {
                error = "callbackUrl must not embed credentials";
                return false;
            }

            std::string host = authority;
            const std::size_t colon = host.find(':');
            if (colon != std::string::npos) {
                const std::string port = host.substr(colon + 1);
                host = host.substr(0, colon);
                if (port.empty() || port.find_first_not_of("0123456789") != std::string::npos) {
                    error = "callbackUrl has an invalid port";
                    return false;
                }
            }
            if (host.empty()) {
                error = "callbackUrl must include a host";
                return false;
            }

            if (isInternalHost(host)) {
                // A partner URL pointing at loopback or the private network
                // would turn this endpoint into an internal request forger.
                error = "callbackUrl must point at a public host";
                return false;
            }

            normalised = url;
            return true;
        }

        /** True for loopback, RFC1918, link-local and other non-public hosts. */
        static bool isInternalHost(std::string host) {
            std::transform(host.begin(), host.end(), host.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            // Strip the IPv6 literal brackets: "[::1]" -> "::1".
            if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
                host = host.substr(1, host.size() - 2);
            }
            const bool isLocalhostName =
                host == "localhost" ||
                (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0);
            if (isLocalhostName || host == "::1" || host == "0.0.0.0" || host == "::") {
                return true;
            }
            if (host == "metadata.google.internal" || host == "169.254.169.254") {
                return true;
            }

            const std::vector<std::string> parts = splitIpv4(host);
            if (parts.size() != 4) {
                return false; // a DNS name; resolution is out of scope here
            }
            const int a = std::stoi(parts[0]);
            const int b = std::stoi(parts[1]);
            if (a == 10) return true;                       // 10.0.0.0/8
            if (a == 127) return true;                      // loopback
            if (a == 0) return true;                        // "this network"
            if (a == 169 && b == 254) return true;          // link-local
            if (a == 172 && b >= 16 && b <= 31) return true; // 172.16.0.0/12
            if (a == 192 && b == 168) return true;          // 192.168.0.0/16
            if (a == 100 && b >= 64 && b <= 127) return true; // CGNAT 100.64/10
            return false;
        }

    private:
        // Splits a dotted-quad into its four octets; empty when malformed.
        static std::vector<std::string> splitIpv4(const std::string &host) {
            std::vector<std::string> parts;
            std::string current;
            for (char c : host) {
                if (c == '.') {
                    parts.push_back(current);
                    current.clear();
                } else if (std::isdigit(static_cast<unsigned char>(c))) {
                    current.push_back(c);
                } else {
                    return {}; // not an IPv4 literal
                }
            }
            parts.push_back(current);
            if (parts.size() != 4) {
                return {};
            }
            for (const auto &part : parts) {
                if (part.empty() || part.size() > 3) {
                    return {};
                }
                if (std::stoi(part) > 255) {
                    return {};
                }
            }
            return parts;
        }
    };

} // namespace data_support::services::magma

#endif //DATASUPPORTAPI_MAGMAPARTNERCALLBACKRULES_H
