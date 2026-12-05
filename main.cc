#include <drogon/drogon.h>

#include <string>

#include "utils/PathUtils.h"

int main() {

    printf("Starting DataSupportApi...\n");
    //Set HTTP listener address and port

    //Load config file
    //drogon::app().loadConfigFile("config.json");
    drogon::app().loadConfigFile("../config.json");

    // Drogon turns "{1}" into ([^/]*) when it compiles a route, so a trailing
    // slash ("/api/v1/magma/admin/subscriptions/") matches the item route with an
    // empty id instead of the collection route. Collapse repeated slashes and drop
    // a trailing one before routing, so "/x/" is the same resource as "/x".
    drogon::app().registerPreRoutingAdvice(
      [](const drogon::HttpRequestPtr &req,
         drogon::AdviceCallback &&,
         drogon::AdviceChainCallback &&chainCallback) {
        const std::string path = req->path();
        const std::string normalised = data_support::utils::normaliseRequestPath(path);
        if (normalised != path) {
          req->setPath(normalised);
        }
        chainCallback();
      });

    drogon::app().registerPostHandlingAdvice(
      [](const drogon::HttpRequestPtr &req,
         const drogon::HttpResponsePtr &resp) {
        // Array of allowed origins
        const std::vector<std::string> allowedOrigins = {
            "http://localhost:3009",
            "https://pos.rhyoliteprime.com",
            "https://wssd-api.graphicnewsplus.com",
            "https://rhyoliteprime.com",
            "https://www.rhyoliteprime.com",
            "https://magnet.rhyoliteprime.com",
            "https://magmanet-admin.rhyoliteprime.gh",
        };

        auto origin = req->getHeader("Origin");
        if (std::find(allowedOrigins.begin(), allowedOrigins.end(), origin) != allowedOrigins.end()) {
          resp->addHeader("Access-Control-Allow-Origin", origin);
          resp->addHeader("Access-Control-Allow-Credentials", "true");
        }

        // Add CORS headers to every response

        resp->addHeader("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
        resp->addHeader("Access-Control-Allow-Headers",
                        "Content-Type, Authorization, Referer, User-Agent, Accept, "
                        "X-Requested-With, Origin, ClientId, ClientSecret, "
                        "X-Magma-Device-Token, X-Magma-Internal-Secret");
      });

    //Run HTTP framework,the method will block in the internal event loop
    drogon::app().run();
    return 0;
}
