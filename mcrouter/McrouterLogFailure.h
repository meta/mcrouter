/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string>

#include "mcrouter/lib/fbi/cpp/LogFailure.h"

namespace facebook {
namespace memcache {

class McrouterOptions;

namespace mcrouter {

std::string routerName(const McrouterOptions& opts);

#define MC_LOG_FAILURE(opts, ...) LOG_FAILURE(routerName(opts), __VA_ARGS__)

// Luna failure logs are not rate-limited by default
#define MC_LOG_LUNA_FAILURE(service, category, msg, ...) \
  facebook::memcache::failure::detail::log(              \
      __FILE__, __LINE__, service, category, msg, true, ##__VA_ARGS__)
// Like MC_LOG_LUNA_FAILURE, but with explicit per-event context.
#define MC_LOG_LUNA_FAILURE_WITH_CONTEXT(service, category, msg, context) \
  facebook::memcache::failure::detail::logWithContext(                    \
      __FILE__,                                                           \
      __LINE__,                                                           \
      service,                                                            \
      category,                                                           \
      msg,                                                                \
      context,                                                            \
      true /* skipRateLimit */)

#define MC_LOG_LUNA_FAILURE_WITH_CONTEXT_PREFIX(             \
    service, category, msg, prefix)                          \
  facebook::memcache::failure::detail::logWithContextPrefix( \
      __FILE__,                                              \
      __LINE__,                                              \
      service,                                               \
      category,                                              \
      msg,                                                   \
      prefix,                                                \
      true /* skipRateLimit */)
} // namespace mcrouter
} // namespace memcache
} // namespace facebook
