/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <string>
#include <unordered_map>

namespace facebook::memcache::mcrouter {

using StandaloneOptionDict = std::unordered_map<std::string, std::string>;

// One router's option dictionaries after the CLI has been applied to its
// flavor. Library and server options are parsed and compared separately.
struct LoadedStandaloneOptions {
  StandaloneOptionDict library;
  StandaloneOptionDict server;
};

struct StandaloneLauncherOverrides {
  StandaloneOptionDict library;
  StandaloneOptionDict server;

  // Set by launcher code, not CLI input. An empty key makes no Luna request.
  std::string lunaRequestSampleKey;
};

} // namespace facebook::memcache::mcrouter
