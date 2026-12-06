/**
 *
 *  MagmaAdminJwtAuthFilter.h
 *
 */

#pragma once

#include <drogon/HttpFilter.h>
using namespace drogon;



class MagmaAdminJwtAuthFilter : public HttpFilter<MagmaAdminJwtAuthFilter>
{
  public:
    MagmaAdminJwtAuthFilter() {}
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;
};


