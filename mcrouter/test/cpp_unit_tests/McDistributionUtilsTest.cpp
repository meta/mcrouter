/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "mcrouter/McDistributionUtils.h"

namespace facebook::memcache::invalidation::test {
using namespace ::testing;

TEST(McDistributionUtilsTest, distributeSetTest) {
  std::string targetRegion = "texas";
  std::string sourceRegion = "altoona";
  std::string message = "test";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  uint64_t resultBucketId = 0;
  bool secureWrites = false;
  folly::F14FastMap<std::string, std::string> resultKvPairs;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto bucketId,
          auto&& kvPairs,
          bool isSecureWrites,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    resultBucketId = bucketId;
    resultKvPairs = kvPairs;
    secureWrites = isSecureWrites;
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};

  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);
  auto req = McSetRequest("key1");
  req.value() = folly::IOBuf(folly::IOBuf::COPY_BUFFER, "value");
  auto result = distributeWriteRequest(
      req, axonCtxPtr, bucketId, targetRegion, sourceRegion, message);
  EXPECT_FALSE(result.has_exception_ptr());
  EXPECT_FALSE(secureWrites);
  EXPECT_EQ(resultBucketId, bucketId);
  EXPECT_EQ(resultKvPairs.size(), 8);

  auto expectedSerialized =
      invalidation::McInvalidationKvPairs::serialize<memcache::McSetRequest>(
          req)
          .to<std::string>();
  EXPECT_TRUE(resultKvPairs.find(kSerialized) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kRegion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kVersion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kPool) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kMessage) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kType) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kOperation) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kSourceRegion) != resultKvPairs.end());

  EXPECT_EQ(resultKvPairs.find(kSerialized)->second, expectedSerialized);

  EXPECT_EQ(resultKvPairs.find(kRegion)->second, targetRegion);
  EXPECT_EQ(resultKvPairs.find(kPool)->second, pool);
  EXPECT_EQ(
      resultKvPairs.find(kVersion)->second,
      folly::to<std::string>(getMcInvalidationVersion()));
  EXPECT_EQ(resultKvPairs.find(kMessage)->second, message);
  EXPECT_EQ(
      static_cast<DistributionType>(
          std::stoi(resultKvPairs.find(kType)->second)),
      DistributionType::Distribution);
  EXPECT_EQ(
      static_cast<DistributionOperation>(
          std::stoi(resultKvPairs.find(kOperation)->second)),
      DistributionOperation::Write);
  EXPECT_EQ(resultKvPairs.find(kSourceRegion)->second, sourceRegion);
}

TEST(McDistributionUtilsTest, distributeSetWithSecurityTest) {
  std::string targetRegion = "texas";
  std::string sourceRegion = "altoona";
  std::string message = "test";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  uint64_t resultBucketId = 0;
  bool secureWrites = false;
  folly::F14FastMap<std::string, std::string> resultKvPairs;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto bucketId,
          auto&& kvPairs,
          bool isSecureWrites,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    resultBucketId = bucketId;
    resultKvPairs = kvPairs;
    secureWrites = isSecureWrites;
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};

  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);
  auto req = McSetRequest("key1");
  req.value() = folly::IOBuf(folly::IOBuf::COPY_BUFFER, "value");
  auto result = distributeWriteRequest(
      req,
      axonCtxPtr,
      bucketId,
      targetRegion,
      sourceRegion,
      message,
      /*secureWrites=*/true);
  EXPECT_FALSE(result.has_exception_ptr());
  EXPECT_TRUE(secureWrites);
  EXPECT_EQ(resultBucketId, bucketId);
  EXPECT_EQ(resultKvPairs.size(), 8);

  auto expectedSerialized =
      invalidation::McInvalidationKvPairs::serialize<memcache::McSetRequest>(
          req)
          .to<std::string>();
  EXPECT_TRUE(resultKvPairs.find(kSerialized) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kRegion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kVersion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kPool) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kMessage) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kType) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kOperation) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kSourceRegion) != resultKvPairs.end());

  EXPECT_EQ(resultKvPairs.find(kSerialized)->second, expectedSerialized);

  EXPECT_EQ(resultKvPairs.find(kRegion)->second, targetRegion);
  EXPECT_EQ(resultKvPairs.find(kPool)->second, pool);
  EXPECT_EQ(
      resultKvPairs.find(kVersion)->second,
      folly::to<std::string>(getMcInvalidationVersion()));
  EXPECT_EQ(resultKvPairs.find(kMessage)->second, message);
  EXPECT_EQ(
      static_cast<DistributionType>(
          std::stoi(resultKvPairs.find(kType)->second)),
      DistributionType::Distribution);
  EXPECT_EQ(
      static_cast<DistributionOperation>(
          std::stoi(resultKvPairs.find(kOperation)->second)),
      DistributionOperation::Write);
  EXPECT_EQ(resultKvPairs.find(kSourceRegion)->second, sourceRegion);
}

TEST(McDistributionUtilsTest, distributeDeleteDirectedTest) {
  std::string targetRegion = "texas";
  std::string sourceRegion = "altoona";
  std::string message = "test";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  uint64_t resultBucketId = 0;
  folly::F14FastMap<std::string, std::string> resultKvPairs;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto bucketId,
          auto&& kvPairs,
          bool,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    resultBucketId = bucketId;
    resultKvPairs = kvPairs;
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};

  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);
  auto req = McDeleteRequest("key1");
  auto result = distributeDeleteRequest(
      req,
      axonCtxPtr,
      bucketId,
      DistributionType::Distribution,
      targetRegion,
      sourceRegion,
      message);
  EXPECT_FALSE(result.has_exception_ptr());
  EXPECT_EQ(resultBucketId, bucketId);
  EXPECT_EQ(resultKvPairs.size(), 8);

  req = mcrouter::addDeleteRequestSource(
      req, memcache::McDeleteRequestSource::CROSS_REGION_DIRECTED_INVALIDATION);

  auto expectedSerialized =
      invalidation::McInvalidationKvPairs::serialize<memcache::McDeleteRequest>(
          req)
          .to<std::string>();
  EXPECT_TRUE(resultKvPairs.find(kSerialized) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kRegion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kVersion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kPool) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kMessage) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kType) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kOperation) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kSourceRegion) != resultKvPairs.end());

  EXPECT_EQ(resultKvPairs.find(kSerialized)->second, expectedSerialized);

  EXPECT_EQ(resultKvPairs.find(kRegion)->second, targetRegion);
  EXPECT_EQ(resultKvPairs.find(kPool)->second, pool);
  EXPECT_EQ(
      resultKvPairs.find(kVersion)->second,
      folly::to<std::string>(getMcInvalidationVersion()));
  EXPECT_EQ(resultKvPairs.find(kMessage)->second, message);
  EXPECT_EQ(
      static_cast<DistributionType>(
          std::stoi(resultKvPairs.find(kType)->second)),
      DistributionType::Distribution);
  EXPECT_EQ(
      static_cast<DistributionOperation>(
          std::stoi(resultKvPairs.find(kOperation)->second)),
      DistributionOperation::Delete);
  EXPECT_EQ(resultKvPairs.find(kSourceRegion)->second, sourceRegion);
}

TEST(McDistributionUtilsTest, distributeDeleteBroadcastTest) {
  std::string targetRegion = "DistributionRoute";
  std::string sourceRegion = "altoona";
  std::string message = "test";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  uint64_t resultBucketId = 0;
  folly::F14FastMap<std::string, std::string> resultKvPairs;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto bucketId,
          auto&& kvPairs,
          bool,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    resultBucketId = bucketId;
    resultKvPairs = kvPairs;
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};

  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);
  auto req = McDeleteRequest("key1");
  auto result = distributeDeleteRequest(
      req,
      axonCtxPtr,
      bucketId,
      DistributionType::Distribution,
      targetRegion,
      sourceRegion,
      message);
  EXPECT_FALSE(result.has_exception_ptr());
  EXPECT_EQ(resultBucketId, bucketId);
  EXPECT_EQ(resultKvPairs.size(), 8);

  req = mcrouter::addDeleteRequestSource(
      req,
      memcache::McDeleteRequestSource::CROSS_REGION_BROADCAST_INVALIDATION);

  auto expectedSerialized =
      invalidation::McInvalidationKvPairs::serialize<memcache::McDeleteRequest>(
          req)
          .to<std::string>();
  EXPECT_TRUE(resultKvPairs.find(kSerialized) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kVersion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kPool) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kMessage) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kType) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kOperation) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kSourceRegion) != resultKvPairs.end());

  EXPECT_EQ(resultKvPairs.find(kSerialized)->second, expectedSerialized);

  EXPECT_EQ(resultKvPairs.find(kPool)->second, pool);
  EXPECT_EQ(
      resultKvPairs.find(kVersion)->second,
      folly::to<std::string>(getMcInvalidationVersion()));
  EXPECT_EQ(resultKvPairs.find(kMessage)->second, message);
  EXPECT_EQ(
      static_cast<DistributionType>(
          std::stoi(resultKvPairs.find(kType)->second)),
      DistributionType::Distribution);
  EXPECT_EQ(
      static_cast<DistributionOperation>(
          std::stoi(resultKvPairs.find(kOperation)->second)),
      DistributionOperation::Delete);
  EXPECT_EQ(resultKvPairs.find(kSourceRegion)->second, sourceRegion);
}

TEST(McDistributionUtilsTest, spoolDeleteTest) {
  std::string targetRegion = "texas";
  std::string sourceRegion = "altoona";
  std::string message = "test";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  uint64_t resultBucketId = 0;
  folly::F14FastMap<std::string, std::string> resultKvPairs;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto bucketId,
          auto&& kvPairs,
          bool,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    resultBucketId = bucketId;
    resultKvPairs = kvPairs;
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};

  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);
  auto req = McDeleteRequest("key1");
  auto result = distributeDeleteRequest(
      req,
      axonCtxPtr,
      bucketId,
      DistributionType::Async,
      targetRegion,
      sourceRegion,
      message);
  EXPECT_FALSE(result.has_exception_ptr());
  EXPECT_EQ(resultBucketId, bucketId);
  EXPECT_EQ(resultKvPairs.size(), 8);

  req = mcrouter::addDeleteRequestSource(
      req, memcache::McDeleteRequestSource::FAILED_INVALIDATION);

  auto expectedSerialized =
      invalidation::McInvalidationKvPairs::serialize<memcache::McDeleteRequest>(
          req)
          .to<std::string>();
  EXPECT_TRUE(resultKvPairs.find(kSerialized) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kRegion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kVersion) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kPool) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kMessage) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kType) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kOperation) != resultKvPairs.end());
  EXPECT_TRUE(resultKvPairs.find(kSourceRegion) != resultKvPairs.end());

  EXPECT_EQ(resultKvPairs.find(kSerialized)->second, expectedSerialized);

  EXPECT_EQ(resultKvPairs.find(kRegion)->second, targetRegion);
  EXPECT_EQ(resultKvPairs.find(kPool)->second, pool);
  EXPECT_EQ(
      resultKvPairs.find(kVersion)->second,
      folly::to<std::string>(getMcInvalidationVersion()));
  EXPECT_EQ(resultKvPairs.find(kMessage)->second, message);
  EXPECT_EQ(
      static_cast<DistributionType>(
          std::stoi(resultKvPairs.find(kType)->second)),
      DistributionType::Async);
  EXPECT_EQ(
      static_cast<DistributionOperation>(
          std::stoi(resultKvPairs.find(kOperation)->second)),
      DistributionOperation::Delete);
  EXPECT_EQ(resultKvPairs.find(kSourceRegion)->second, sourceRegion);
}

// The dedup key passed to the write proxy is the request key, so all writes to
// the same key collapse within the proxy's dedup window (hot-key suppression)
// regardless of value, while writes to different keys never collapse.
TEST(McDistributionUtilsTest, distributeSetKeyBasedDedupeKeyTest) {
  std::string targetRegion = "texas";
  std::string sourceRegion = "altoona";
  std::string pool = "main";
  uint64_t bucketId = 234532;
  std::optional<std::string> resultDedupeKey;

  facebook::memcache::mcrouter::AxonProxyWriteFn writeProxyFn =
      [&](auto,
          auto&&,
          bool,
          std::optional<std::string> dedupeKey) -> folly::exception_wrapper {
    resultDedupeKey = std::move(dedupeKey);
    return folly::exception_wrapper();
  };

  auto axonCtx = mcrouter::AxonContext{
      .fallbackAsynclog = false,
      .allDelete = false,
      .writeProxyFn = writeProxyFn,
      .defaultRegionFilter = sourceRegion,
      .poolFilter = pool};
  auto axonCtxPtr =
      std::make_shared<facebook::memcache::mcrouter::AxonContext>(axonCtx);

  auto makeReq = [](folly::StringPiece key, folly::StringPiece value) {
    auto req = McSetRequest(key);
    req.value() = folly::IOBuf(folly::IOBuf::COPY_BUFFER, value);
    return req;
  };

  // Dedup key is the request key itself.
  auto req = makeReq("key1", "value");
  EXPECT_FALSE(distributeWriteRequest(
                   req, axonCtxPtr, bucketId, targetRegion, sourceRegion)
                   .has_exception_ptr());
  ASSERT_TRUE(resultDedupeKey.has_value());
  EXPECT_EQ(*resultDedupeKey, "key1");
  const auto firstKey = *resultDedupeKey;

  // Same key, different value -> same dedup key (collapses the hot key).
  resultDedupeKey.reset();
  auto sameKeyReq = makeReq("key1", "value2");
  EXPECT_FALSE(distributeWriteRequest(
                   sameKeyReq, axonCtxPtr, bucketId, targetRegion, sourceRegion)
                   .has_exception_ptr());
  ASSERT_TRUE(resultDedupeKey.has_value());
  EXPECT_EQ(*resultDedupeKey, firstKey);

  // Different key -> different dedup key (must NOT collapse).
  resultDedupeKey.reset();
  auto otherKeyReq = makeReq("key2", "value");
  EXPECT_FALSE(
      distributeWriteRequest(
          otherKeyReq, axonCtxPtr, bucketId, targetRegion, sourceRegion)
          .has_exception_ptr());
  ASSERT_TRUE(resultDedupeKey.has_value());
  EXPECT_NE(*resultDedupeKey, firstKey);
}

namespace {
folly::F14FastMap<std::string, std::string> distributeSetKvPairs(
    const McSetRequest& req,
    bool propagateCat,
    bool propagateKcbIdentity = false) {
  folly::F14FastMap<std::string, std::string> kvPairs;
  auto axonCtx = std::make_shared<mcrouter::AxonContext>();
  axonCtx->writeProxyFn =
      [&](auto,
          auto&& payload,
          bool,
          const std::optional<std::string>&) -> folly::exception_wrapper {
    kvPairs = payload;
    return folly::exception_wrapper();
  };
  EXPECT_FALSE(distributeWriteRequest(
                   req,
                   axonCtx,
                   /*bucketId=*/1,
                   "texas",
                   "altoona",
                   std::nullopt,
                   /*secureWrites=*/false,
                   propagateCat,
                   propagateKcbIdentity)
                   .has_exception_ptr());
  return kvPairs;
}
} // namespace

TEST(McDistributionUtilsTest, distributeSetAddsCatWhenEnabled) {
  auto req = McSetRequest("key1");
  req.setCryptoAuthToken("serialized_cat");

  const auto kvPairs = distributeSetKvPairs(req, /*propagateCat=*/true);

  const auto it = kvPairs.find(kCryptoAuthToken);
  ASSERT_TRUE(it != kvPairs.end());
  EXPECT_EQ(it->second, "serialized_cat");
}

TEST(McDistributionUtilsTest, distributeSetOmitsCatWhenDisabled) {
  auto req = McSetRequest("key1");
  req.setCryptoAuthToken("serialized_cat");

  const auto kvPairs = distributeSetKvPairs(req, /*propagateCat=*/false);

  EXPECT_TRUE(kvPairs.find(kCryptoAuthToken) == kvPairs.end());
}

TEST(McDistributionUtilsTest, distributeSetOmitsCatWhenRequestHasNone) {
  const auto kvPairs =
      distributeSetKvPairs(McSetRequest("key1"), /*propagateCat=*/true);

  EXPECT_TRUE(kvPairs.find(kCryptoAuthToken) == kvPairs.end());
}

TEST(McDistributionUtilsTest, distributeSetAddsKcbIdentityWhenEnabled) {
  auto req = McSetRequest("key1");
  req.setKcbIdentity("kcb_acl");

  const auto kvPairs = distributeSetKvPairs(
      req, /*propagateCat=*/false, /*propagateKcbIdentity=*/true);

  const auto it = kvPairs.find(kKcbIdentity);
  ASSERT_TRUE(it != kvPairs.end());
  EXPECT_EQ(it->second, "kcb_acl");
}

TEST(McDistributionUtilsTest, distributeSetOmitsKcbIdentityWhenDisabled) {
  auto req = McSetRequest("key1");
  req.setKcbIdentity("kcb_acl");

  const auto kvPairs = distributeSetKvPairs(
      req, /*propagateCat=*/true, /*propagateKcbIdentity=*/false);

  EXPECT_TRUE(kvPairs.find(kKcbIdentity) == kvPairs.end());
}

TEST(McDistributionUtilsTest, distributeSetOmitsKcbIdentityWhenRequestHasNone) {
  const auto kvPairs = distributeSetKvPairs(
      McSetRequest("key1"),
      /*propagateCat=*/false,
      /*propagateKcbIdentity=*/true);

  EXPECT_TRUE(kvPairs.find(kKcbIdentity) == kvPairs.end());
}

namespace {
McSetRequest setRequestUnder(
    folly::StringPiece key,
    std::optional<folly::StringPiece> kcbIdentity) {
  McSetRequest req(key);
  if (kcbIdentity.has_value()) {
    req.setKcbIdentity(*kcbIdentity);
  }
  return req;
}

std::optional<std::string> distributeSetDedupeKey(
    const McSetRequest& req,
    bool propagateKcbIdentity) {
  std::optional<std::string> dedupeKey;
  auto axonCtx = std::make_shared<mcrouter::AxonContext>();
  axonCtx->writeProxyFn =
      [&](auto,
          auto&&,
          bool,
          std::optional<std::string> key) -> folly::exception_wrapper {
    dedupeKey = std::move(key);
    return folly::exception_wrapper();
  };
  EXPECT_FALSE(distributeWriteRequest(
                   req,
                   axonCtx,
                   /*bucketId=*/1,
                   "texas",
                   "altoona",
                   std::nullopt,
                   /*secureWrites=*/false,
                   /*propagateCat=*/false,
                   propagateKcbIdentity)
                   .has_exception_ptr());
  return dedupeKey;
}
} // namespace

// SETs to one key under two KCB identities are two items at the destination,
// so the write proxy must not collapse them; repeats under one identity still
// collapse.
TEST(McDistributionUtilsTest, distributeSetDedupeKeySeparatesKcbIdentities) {
  const auto dedupeKey = distributeSetDedupeKey(
      setRequestUnder("key1", "acl_a"), /*propagateKcbIdentity=*/true);
  ASSERT_TRUE(dedupeKey.has_value());

  EXPECT_EQ(
      distributeSetDedupeKey(setRequestUnder("key1", "acl_a"), true),
      dedupeKey);
  EXPECT_NE(
      distributeSetDedupeKey(setRequestUnder("key1", "acl_b"), true),
      dedupeKey);
  EXPECT_NE(
      distributeSetDedupeKey(setRequestUnder("key2", "acl_a"), true),
      dedupeKey);
  EXPECT_NE(
      distributeSetDedupeKey(setRequestUnder("key1", std::nullopt), true),
      dedupeKey);
}

TEST(
    McDistributionUtilsTest,
    distributeSetDedupeKeyIsRequestKeyWithoutIdentity) {
  EXPECT_EQ(
      distributeSetDedupeKey(
          setRequestUnder("key1", "acl_a"), /*propagateKcbIdentity=*/false),
      "key1");
  EXPECT_EQ(
      distributeSetDedupeKey(
          setRequestUnder("key1", std::nullopt), /*propagateKcbIdentity=*/true),
      "key1");
}
} // namespace facebook::memcache::invalidation::test
