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

// The two option dictionaries can affect legacy startup without a Luna request.
struct StandaloneLauncherOverrides {
  StandaloneOptionDict library;
  StandaloneOptionDict server;

  // Launcher code sets this sample key to request a Luna overlay. It is not a
  // CLI input or an authorization decision; an empty key makes no request.
  std::string lunaOverrideRequestKey;
};

} // namespace facebook::memcache::mcrouter
