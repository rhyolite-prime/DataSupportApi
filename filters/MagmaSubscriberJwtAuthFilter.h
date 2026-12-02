/**
 *
 *  MagmaSubscriberJwtAuthFilter.h
 *
 */

#pragma once

#include <drogon/HttpFilter.h>
using namespace drogon;



class MagmaSubscriberJwtAuthFilter : public HttpFilter<MagmaSubscriberJwtAuthFilter>
{
  public:
    MagmaSubscriberJwtAuthFilter() {}
    void doFilter(const HttpRequestPtr &req,
                  FilterCallback &&fcb,
                  FilterChainCallback &&fccb) override;
};


