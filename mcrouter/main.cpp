/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <glog/logging.h>

#include <folly/Singleton.h>
#include <folly/init/Init.h>

#include "mcrouter/StandaloneUtils.h"
#include "mcrouter/options.h"
#include "mcrouter/standalone_options.h"

using namespace facebook::memcache;
using namespace facebook::memcache::mcrouter;

namespace {

McrouterOptions opts;
McrouterStandaloneOptions standaloneOpts;

} // anonymous namespace

int main(int argc, char** argv) {
  FLAGS_v = 1;
  FLAGS_logtostderr = 1;
  folly::Init init(
      &argc, &argv, folly::InitOptions{}.removeFlags(false).useGFlags(false));

  CmdLineOptions cmdLineOpts =
      parseCmdLineOptions(argc, argv, MCROUTER_PACKAGE_STRING);

  const auto loaded = loadStandaloneOptions(cmdLineOpts);

  setupStandaloneMcrouter(
      "mcrouter" /* default serviceName */,
      cmdLineOpts,
      loaded,
      opts,
      standaloneOpts);

  runStandaloneMcrouter(cmdLineOpts, opts, standaloneOpts);

  return 0;
}
