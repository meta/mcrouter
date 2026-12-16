/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <getopt.h>

#include <string>
#include <unordered_map>
#include <vector>

#include <folly/system/HardwareConcurrency.h>
#include <gtest/gtest.h>

#include "mcrouter/StandaloneUtils.h"

using namespace facebook::memcache;
using namespace facebook::memcache::mcrouter;

namespace {

CmdLineOptions parse(std::vector<std::string> args) {
  std::vector<char*> argv;
  argv.reserve(args.size());
  for (auto& arg : args) {
    argv.push_back(arg.data());
  }
  // glibc: 0 (not 1) fully reinitializes getopt_long between parses.
  optind = 0;
  return parseCmdLineOptions(static_cast<int>(argv.size()), argv.data());
}

struct BuiltOptions {
  McrouterOptions opts;
  McrouterStandaloneOptions standaloneOpts;
};

BuiltOptions build(const std::string& serviceName, const std::string& port) {
  auto cmdLineOpts =
      parse({"mcrouter", "--port", port, "--config", "file:/dev/null"});
  const auto loaded = loadStandaloneOptions(cmdLineOpts);

  BuiltOptions res;
  buildStandaloneOptions(
      serviceName, cmdLineOpts, loaded, res.opts, res.standaloneOpts);
  return res;
}

} // namespace

TEST(StandaloneUtilsTest, BuildStandaloneOptionsIsRepeatablePerRouter) {
  initStandaloneProcessEarly(
      parse({"mcrouter", "--port", "5000", "--config", "file:/dev/null"}), {});

  auto a = build("svcA", "5001");
  auto b = build("svcB", "5002");

  EXPECT_EQ("svcA", a.opts.service_name);
  EXPECT_EQ("5001", a.opts.router_name);
  EXPECT_EQ(std::vector<uint16_t>{5001}, a.standaloneOpts.ports);

  EXPECT_EQ("svcB", b.opts.service_name);
  EXPECT_EQ("5002", b.opts.router_name);
  EXPECT_EQ(std::vector<uint16_t>{5002}, b.standaloneOpts.ports);
}

TEST(StandaloneUtilsTest, CliReplacesConfigParamsBeforeApplyingKeyPatch) {
  const auto cmd = parse(
      {"mcrouter",
       "--port=5000",
       "--config=file:/dev/null",
       "--config-params=discard:old",
       "--config-params=keep:cli,shared:cli",
       "--additional-config-params=shared:first,,extra:patch,shared:last,"});
  const auto loaded = loadStandaloneOptions(cmd);
  McrouterOptions options;
  McrouterStandaloneOptions standalone;
  buildStandaloneOptions("svc", cmd, loaded, options, standalone);

  const decltype(options.config_params) expected{
      {"keep", "cli"}, {"shared", "last"}, {"extra", "patch"}};
  EXPECT_EQ(options.config_params, expected);
}

TEST(StandaloneUtilsTest, ResolvesProxyCountUsingMultiplierAndThreshold) {
  const auto cores = folly::available_concurrency();
  ASSERT_GT(cores, 0);
  McrouterOptions options;
  options.num_proxies = 17;
  McrouterStandaloneOptions standalone;

  for (double multiplier : {0., -1.}) {
    standalone.core_multiplier = multiplier;
    EXPECT_TRUE(resolveStandaloneNumProxies(standalone, options));
    EXPECT_EQ(options.num_proxies, 17);
  }
  standalone.core_multiplier = 2;
  standalone.core_multiplier_threshold = cores + 1;
  EXPECT_TRUE(resolveStandaloneNumProxies(standalone, options));
  EXPECT_EQ(options.num_proxies, 17);
  standalone.core_multiplier_threshold = cores;
  EXPECT_TRUE(resolveStandaloneNumProxies(standalone, options));
  EXPECT_EQ(options.num_proxies, cores * 2);
}

TEST(StandaloneUtilsDeathTest, StartupRejectsOverflowingMultiplier) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        auto cmd = parse({"mcrouter", "--port", "5000"});
        McrouterOptions options;
        McrouterStandaloneOptions standalone;
        buildStandaloneOptions(
            "svc",
            cmd,
            {.server = {{"ports", "5000"}, {"core_multiplier", "1e100"}}},
            options,
            standalone);
      },
      ::testing::ExitedWithCode(kExitStatusUnrecoverableError),
      "proxy count out of range");
}
