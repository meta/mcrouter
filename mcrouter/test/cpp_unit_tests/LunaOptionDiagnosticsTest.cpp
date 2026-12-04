/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <folly/ScopeGuard.h>

#include "mcrouter/lib/fbi/cpp/LogFailure.h"
#include "mcrouter/options.h"
#include "mcrouter/standalone_options.h"

namespace facebook::memcache {
namespace {
constexpr auto kInvalid = "synthetic-invalid-value";
constexpr auto kProcessContext = "synthetic-process-context";

TEST(LunaOptionDiagnosticsTest, ResolvedAndLegacyUseSameValueDiagnostics) {
  McrouterOptions current;
  ASSERT_TRUE(current
                  .updateFromDict(
                      {{"num_proxies", "4"},
                       {"config_str", "current-route"},
                       {"config_params", "cmd:legacy::worker"}})
                  .empty());
  auto expected = current.clone();
  EXPECT_TRUE(current.compareResolved(expected).empty());
  const std::unordered_map<std::string, std::string> changes{
      {"num_proxies", "9"},
      {"config_str", "luna-route"},
      {"config_params", "cmd:luna::worker"}};
  ASSERT_TRUE(expected.updateFromDict(changes).empty());
  const auto legacy = current.compare(expected.toDict());
  const auto resolved = current.compareResolved(expected);
  const auto diagnostics = [](const auto& mismatches) {
    std::vector<std::pair<std::string_view, std::string_view>> result;
    result.reserve(mismatches.size());
    for (const auto& mismatch : mismatches) {
      result.emplace_back(mismatch.optionName, mismatch.errorMsg);
    }
    return result;
  };
  ASSERT_EQ(legacy.size(), 3);
  EXPECT_EQ(diagnostics(resolved), diagnostics(legacy));
  EXPECT_TRUE(expected.compareResolved(expected).empty());
  try {
    current.compareResolved(mcrouter::McrouterStandaloneOptions{});
    FAIL() << "Expected different option schemas to fail";
  } catch (const std::logic_error& e) {
    EXPECT_EQ(std::string_view(e.what()), "Option schemas differ");
  }
}

TEST(LunaOptionDiagnosticsTest, ResolvedDoubleAndStringVectorCompareByValue) {
  mcrouter::McrouterStandaloneOptions current;
  current.core_multiplier = 1.5;
  current.listen_addresses = {"::1", "127.0.0.1"};
  auto expected = current.clone();
  EXPECT_TRUE(current.compareResolved(expected).empty());

  expected.core_multiplier = 2.25;
  auto differences = current.compareResolved(expected);
  ASSERT_EQ(differences.size(), 1);
  EXPECT_EQ(differences.front().optionName, "core_multiplier");

  expected.core_multiplier = current.core_multiplier;
  expected.listen_addresses = {"::1", "192.0.2.1"};
  differences = current.compareResolved(expected);
  ASSERT_EQ(differences.size(), 1);
  EXPECT_EQ(differences.front().optionName, "listen_addresses");

  current.listen_addresses = {"first,second", "third"};
  expected.listen_addresses = {"first", "second,third"};
  ASSERT_EQ(
      current.toDict().at("listen_addresses"),
      expected.toDict().at("listen_addresses"));
  differences = current.compareResolved(expected);
  ASSERT_EQ(differences.size(), 1);
  EXPECT_EQ(differences.front().optionName, "listen_addresses");
}

TEST(LunaOptionDiagnosticsTest, DefaultParsingRetainsLegacyDiagnostics) {
  std::vector<std::string> messages;
  ASSERT_TRUE(
      failure::addHandler(
          {"legacy_diagnostics_test",
           [&](auto, auto, auto, auto, auto message, const auto&, bool) {
             messages.push_back(message.str());
           }}));
  SCOPE_EXIT {
    failure::removeHandler("legacy_diagnostics_test");
  };
  McrouterOptions options;
  const auto errors = options.updateFromDict(
      {{"config_params", "cmd:cache::worker,cmd:duplicate"},
       {"unknown_test_option", "unknown-value"},
       {"num_proxies", kInvalid}});
  ASSERT_EQ(errors.size(), 1);
  EXPECT_EQ(errors.front().requestedValue, kInvalid);
  EXPECT_TRUE(errors.front().errorMsg.starts_with(
      "couldn't convert value to integer. Exception: "));
  EXPECT_NE(errors.front().errorMsg.find(kInvalid), std::string::npos);
  EXPECT_EQ(options.config_params.at("cmd"), "cache::worker");
  ASSERT_EQ(messages.size(), 2);
  EXPECT_EQ(
      messages[0],
      "Duplicate key 'cmd' in string map option: using value 'cache::worker', ignoring 'duplicate'.");
  EXPECT_NE(
      messages[1].find("unknown_test_option=unknown-value"), std::string::npos);
  const auto differences = options.compare({{"config_str", kInvalid}});
  for (const auto& error : differences) {
    if (error.optionName == "config_str") {
      EXPECT_EQ(error.lunaValue, kInvalid);
      EXPECT_NE(error.errorMsg.find(kInvalid), std::string::npos);
      return;
    }
  }
  FAIL() << "Expected a config_str mismatch";
}

TEST(LunaOptionDiagnosticsTest, EmptyEventContextExcludesProcessContext) {
  using Context = std::map<std::string, std::string>;
  std::vector<Context> contexts;
  failure::setServiceContext("mcrouter", kProcessContext);
  SCOPE_EXIT {
    failure::removeHandler("empty_context_diagnostics_test");
    failure::setServiceContext("mcrouter", "");
  };
  ASSERT_TRUE(
      failure::addHandler(
          {"empty_context_diagnostics_test",
           [&](auto, auto, auto, auto, auto, const auto& values, bool) {
             contexts.push_back(values);
           }}));

  failure::detail::logWithContext(
      __FILE__,
      __LINE__,
      "luna",
      failure::Category::kOther,
      "migration",
      "",
      true /* skipRateLimit */);
  ASSERT_EQ(contexts.size(), 1);
  EXPECT_TRUE(contexts.front().empty());

  LOG_FAILURE("mcrouter", failure::Category::kOther, "legacy");
  ASSERT_EQ(contexts.size(), 2);
  EXPECT_EQ(contexts.back().at("mcrouter"), kProcessContext);
}

TEST(LunaOptionDiagnosticsTest, ContextPrefixPreservesProcessSnapshot) {
  using Context = std::map<std::string, std::string>;
  std::vector<Context> observed;
  constexpr auto marker = "caller=embedded;section=libmcrouter";
  constexpr auto conflictingValue = "caller=native_standalone;section=fake";
  failure::setServiceContext("unified-specific", conflictingValue);
  failure::setServiceContext("unified-other", "synthetic-config");
  SCOPE_EXIT {
    failure::removeHandler("context_prefix_test");
    failure::setServiceContext("unified-specific", "");
    failure::setServiceContext("unified-other", "");
  };
  ASSERT_TRUE(
      failure::addHandler(
          {"context_prefix_test",
           [&](auto, auto, auto, auto, auto, const auto& values, bool skip) {
             EXPECT_TRUE(skip);
             observed.push_back(values);
           }}));
  const auto emit = [&](const char* service, const char* prefix) {
    failure::detail::logWithContextPrefix(
        __FILE__,
        __LINE__,
        service,
        failure::Category::kOther,
        "migration",
        prefix,
        true /* skipRateLimit */);
  };
  emit("unified-specific", marker);
  emit("unified-fallback", marker);
  emit("unified-specific", "");
  ASSERT_EQ(observed.size(), 3);
  EXPECT_EQ(
      observed[0].at("unified-specific"),
      std::string(marker) + "\n" + conflictingValue);
  EXPECT_EQ(observed[0].at("unified-other"), "synthetic-config");
  // Other tests may have registered process context. Check the prefix and
  // the complete lines for this fixture without assuming no other entries.
  const auto& fallback = observed[1].at("unified-fallback");
  EXPECT_TRUE(fallback.starts_with("caller=embedded;section=libmcrouter\n"));
  EXPECT_NE(
      fallback.find("\nunified-other: synthetic-config\n"), std::string::npos);
  EXPECT_NE(
      fallback.find(
          "\nunified-specific: caller=native_standalone;section=fake\n"),
      std::string::npos);
  EXPECT_EQ(observed[1].at("unified-specific"), conflictingValue);
  EXPECT_EQ(observed[2].at("unified-specific"), conflictingValue);
  EXPECT_FALSE(observed[2].contains("unified-fallback"));
}

TEST(LunaOptionDiagnosticsTest, EventContextDoesNotReplaceLegacyContext) {
  using Context = std::map<std::string, std::string>;
  std::vector<Context> contexts;
  std::vector<bool> skipRateLimit;
  failure::setServiceContext("mcrouter", kProcessContext);
  ASSERT_TRUE(
      failure::addHandler(
          {"context_diagnostics_test",
           [&](auto, auto, auto, auto, auto, const auto& values, bool skip) {
             contexts.push_back(values);
             skipRateLimit.push_back(skip);
           }}));
  SCOPE_EXIT {
    failure::removeHandler("context_diagnostics_test");
    failure::setServiceContext("mcrouter", "");
  };

  failure::detail::logWithContext(
      __FILE__,
      __LINE__,
      "luna",
      failure::Category::kOther,
      "migration",
      "caller=embedded",
      true /* skipRateLimit */);
  LOG_FAILURE("mcrouter", failure::Category::kOther, "legacy");
  ASSERT_EQ(contexts.size(), 2);
  EXPECT_EQ(contexts[0], (Context{{"luna", "caller=embedded"}}));
  EXPECT_EQ(contexts[1].at("mcrouter"), kProcessContext);
  EXPECT_EQ(skipRateLimit, (std::vector<bool>{true, false}));
}
} // namespace
} // namespace facebook::memcache
