/**
 *
 *  MagmaSubscriberJwtAuthFilter.cc
 *
 */

#include "MagmaSubscriberJwtAuthFilter.h"

#include <drogon/HttpAppFramework.h>
#include <jwt-cpp/jwt.h>
#include "dto/BaseApiResponse.h"

using namespace drogon;


void MagmaSubscriberJwtAuthFilter::doFilter(const HttpRequestPtr &req,
                         FilterCallback &&fcb,
                         FilterChainCallback &&fccb)
{

    LOG_DEBUG << "JwtAuthFilter::doFilter called";
    LOG_DEBUG << "Method: " << req->getMethodString();

    if (req->getMethod() == Options) {
        LOG_DEBUG << "OPTIONS request, bypassing auth";
        fccb();
        return;
    }

    // Extract the Authorization header
  auto authHeader = req->getHeader("Authorization");
  LOG_DEBUG << "Authorization header (capitalized): '" << authHeader << "'";

  if (authHeader.empty()) {
    authHeader = req->getHeader("authorization");
    LOG_DEBUG << "Authorization header (lowercase): '" << authHeader << "'";
  }

  if (authHeader.empty() || authHeader.substr(0, 7) != "Bearer ") {
    LOG_WARN << "Authorization header is missing or invalid. Header value: '" << authHeader << "'";
    data_support::dto::BaseApiResponse response;
    response.success = false;
    response.error["message"] = "Authorization header is missing or invalid";
    auto resp = HttpResponse::newHttpJsonResponse(response.toJson());
    resp->setStatusCode(k401Unauthorized);
    fcb(resp);
    return;
  }

  // Extract the token
  std::string token = authHeader.substr(7);
  //LOG_DEBUG << "Extracted token: " << token.substr(0, 20) << "...";

  try {
    // Get JWT config
    auto &app = drogon::app();
    auto customConfig = app.getCustomConfig();
    std::string jwtSecurityKey =
        customConfig["JwtBearer"]["JwtSecurityKey"].asString();
    std::string jwtIssuer = customConfig["JwtBearer"]["JwtIssuer"].asString();

    LOG_DEBUG << "JWT Issuer from config: " << jwtIssuer;

    // Verify token
    auto verifier = jwt::verify()
                        .allow_algorithm(jwt::algorithm::hs256{jwtSecurityKey})
                        .with_issuer(jwtIssuer);

    auto decoded = jwt::decode(token);
    verifier.verify(decoded);

    LOG_DEBUG << "Token verified successfully";

    // Extract claims and store in request attributes
    if (!decoded.has_payload_claim("subscriberId")) {
      LOG_WARN << "Verified JWT is missing the subscriberId claim; rejecting";
      data_support::dto::BaseApiResponse response;
      response.success = false;
      response.error["message"] = "Token is not a subscriber session";
      auto resp = HttpResponse::newHttpJsonResponse(response.toJson());
      resp->setStatusCode(k401Unauthorized);
      fcb(resp);
      return;
    }

    auto userId = decoded.get_payload_claim("subscriberId").as_string();
    req->attributes()->insert("subscriberId", userId);
    LOG_DEBUG << "Extracted subscriberId: " << userId;

    if (decoded.has_payload_claim("role")) {
      auto role = decoded.get_payload_claim("role").as_string();
      req->attributes()->insert("role", role);
    }

    if (decoded.has_payload_claim("businessId")) {
      auto businessId = decoded.get_payload_claim("businessId").as_string();
      req->attributes()->insert("businessId", businessId);
    }

    if (decoded.has_payload_claim("email")) {
      auto email = decoded.get_payload_claim("email").as_string();
      req->attributes()->insert("email", email);
      LOG_DEBUG << "Extracted email: " << email;
    }

    if (decoded.has_payload_claim("fullName")) {
      auto fullName = decoded.get_payload_claim("fullName").as_string();
      req->attributes()->insert("fullName", fullName);
      LOG_DEBUG << "Extracted fullName: " << fullName;
    }

    if (decoded.has_payload_claim("msisdn")) {
      auto msisdn = decoded.get_payload_claim("msisdn").as_string();
      req->attributes()->insert("msisdn", msisdn);
      LOG_DEBUG << "Extracted msisdn: " << msisdn;
    }

    // Token is valid, continue to the next filter or handler
    LOG_DEBUG << "Calling next filter/handler";
    fccb();

  } catch (const std::exception &e) {
    LOG_ERROR << "Token validation failed: " << e.what();
    data_support::dto::BaseApiResponse response;
    response.success = false;
    response.error["message"] = std::string("Token validation failed: ") + e.what();
    auto resp = HttpResponse::newHttpJsonResponse(response.toJson());
    resp->setStatusCode(k401Unauthorized);
    fcb(resp);
  }
}
