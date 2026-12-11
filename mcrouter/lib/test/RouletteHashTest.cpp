/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mcrouter/lib/RouletteHash.h"

#include <algorithm>
#include <numeric>
#include <random>
#include <unordered_map>

#include <fmt/format.h>
#include <folly/CpuId.h>
#include <folly/Portability.h>
#include <gtest/gtest.h>

#if FOLLY_AARCH64 && defined(__linux__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

using facebook::memcache::RouletteHash;
using Isa = RouletteHash::Isa;

namespace {

struct Pool {
  std::vector<std::string> tags;
  std::vector<double> weights;
};

Pool makePool(size_t n, std::mt19937_64& rng, double zeroFrac = 0) {
  Pool p;
  std::uniform_real_distribution<double> w(0.2, 1.0);
  std::uniform_real_distribution<double> u(0, 1);
  for (size_t i = 0; i < n; ++i) {
    p.tags.push_back(fmt::format("host{}:11211", i));
    p.weights.push_back(u(rng) < zeroFrac ? 0.0 : w(rng));
  }
  return p;
}

std::vector<std::string> makeKeys(size_t n) {
  std::vector<std::string> keys;
  keys.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    keys.push_back(fmt::format("shard:{}", i));
  }
  return keys;
}

// Destination tag per key.
std::vector<std::string> place(
    const RouletteHash& h,
    const Pool& p,
    const std::vector<std::string>& keys) {
  std::vector<std::string> out;
  out.reserve(keys.size());
  for (auto& k : keys) {
    out.push_back(p.tags[h(k)]);
  }
  return out;
}

const char* isaName(Isa isa) {
  switch (isa) {
    case Isa::kScalar:
      return "scalar";
    case Isa::kAvx2:
      return "avx2";
    case Isa::kAvx2Vaes:
      return "avx2vaes";
    case Isa::kAvx512:
      return "avx512";
    case Isa::kNeon:
      return "neon";
  }
  return "unknown";
}

// Checked independently of bestIsa(), from what the CPU reports.
bool cpuHasNeonAes() {
#if FOLLY_AARCH64 && defined(__linux__)
  return (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
#elif FOLLY_AARCH64 && defined(__ARM_FEATURE_AES)
  return true;
#else
  return false;
#endif
}

// Every SIMD path this CPU can run, including kAvx512, which bestIsa() never
// selects but lookup() still accepts.
std::vector<Isa> supportedIsas() {
  std::vector<Isa> isas;
  if (cpuHasNeonAes()) {
    isas.push_back(Isa::kNeon);
  }
#if FOLLY_X64
  const folly::CpuId cpu;
  if (cpu.aes() && cpu.bmi1() && cpu.avx2()) {
    isas.push_back(Isa::kAvx2);
    if (cpu.vaes()) {
      isas.push_back(Isa::kAvx2Vaes);
#ifndef DISABLE_AVX512
      if (cpu.avx512f() && cpu.avx512bw()) {
        isas.push_back(Isa::kAvx512);
      }
#endif
    }
  }
#endif
#ifndef MCROUTER_OSS_BUILD
  if (isas.empty()) {
    ADD_FAILURE() << "no SIMD path supported";
  }
#endif
  return isas;
}

constexpr RouletteHash::Options kOpts{1, 64, 16};

} // namespace

// Which SIMD paths the other tests compare with scalar depends on the CPU, so
// log them.
TEST(RouletteHash, BestIsaMatchesCpu) {
  const Isa best = RouletteHash::bestIsa();
  std::string tested;
  for (Isa isa : supportedIsas()) {
    tested += fmt::format(" {}", isaName(isa));
  }
  fmt::print("bestIsa: {}; SIMD paths tested:{}\n", isaName(best), tested);
  EXPECT_NE(best, Isa::kAvx512);
#if FOLLY_X64
  const folly::CpuId cpu;
  if (cpu.aes() && cpu.bmi1() && cpu.avx2()) {
    EXPECT_EQ(best, cpu.vaes() ? Isa::kAvx2Vaes : Isa::kAvx2);
  } else {
    EXPECT_EQ(best, Isa::kScalar);
  }
#elif FOLLY_AARCH64
  EXPECT_EQ(best, cpuHasNeonAes() ? Isa::kNeon : Isa::kScalar);
#endif
}

TEST(RouletteHash, IsaPathsAgree) {
  std::mt19937_64 rng(1);
  auto keys = makeKeys(20000);
  {
    // Covers every replication factor from 256 copies down to 1.
    for (size_t n : {1, 2, 17, 40, 100, 200, 512, 800, 3000, 5000}) {
      for (uint32_t vnodes : {1, 3}) {
        for (double scale : {1.0, 4.0, 256.0}) {
          Pool p = makePool(n, rng, 0.2);
          p.weights[0] = 1.0; // keep at least one positive weight
          RouletteHash h(p.tags, p.weights, {vnodes, scale, 12});
          for (auto& k : keys) {
            const uint32_t ref = h.lookup(k, Isa::kScalar);
            for (Isa isa : supportedIsas()) {
              ASSERT_EQ(ref, h.lookup(k, isa))
                  << "n=" << n << " vnodes=" << vnodes << " scale=" << scale;
            }
          }
        }
      }
    }
  }
}

// Walks that cross lap 256, where lapSeed() switches to the lap group's seed,
// and walks that exhaust kMaxLaps, on rings stored as fewer than 256 copies.
// All weights are 1. At scale 10^5 walks average about 1000 laps. At scale 2^24
// the threshold is 1, the smallest positive one: about 98% of walks exhaust
// kMaxLaps on the 100-vnode ring (64 copies) and 37% on the 4100-vnode ring
// (1 copy).
TEST(RouletteHash, IsaPathsAgreeOnLongWalks) {
  struct Case {
    size_t n;
    double scale;
    size_t keys;
  };
  for (const Case& c :
       {Case{100, 1e5, 2000},
        Case{100, 16777216, 200},
        Case{4100, 16777216, 16}}) {
    Pool p;
    for (size_t i = 0; i < c.n; ++i) {
      p.tags.push_back(fmt::format("host{}", i));
      p.weights.push_back(1.0);
    }
    RouletteHash h(p.tags, p.weights, {1, c.scale, 12});
    for (auto& k : makeKeys(c.keys)) {
      const uint32_t ref = h.lookup(k, Isa::kScalar);
      for (Isa isa : supportedIsas()) {
        ASSERT_EQ(ref, h.lookup(k, isa))
            << "n=" << c.n << " scale=" << c.scale << " isa=" << isaName(isa);
      }
    }
  }
}

TEST(RouletteHash, OrderIndependent) {
  std::mt19937_64 rng(2);
  auto keys = makeKeys(100000);
  Pool p = makePool(2000, rng);
  RouletteHash h(p.tags, p.weights, kOpts);

  std::vector<size_t> perm(p.tags.size());
  std::iota(perm.begin(), perm.end(), 0);
  std::shuffle(perm.begin(), perm.end(), rng);
  Pool q;
  for (auto i : perm) {
    q.tags.push_back(p.tags[i]);
    q.weights.push_back(p.weights[i]);
  }
  EXPECT_EQ(
      place(h, p, keys),
      place(RouletteHash(q.tags, q.weights, kOpts), q, keys));
}

// Small pools at the default scale make walks lap the ring many times.
const std::vector<std::pair<size_t, RouletteHash::Options>> kConsistencyPools =
    {{3, {}}, {8, {}}, {20, {}}, {2000, kOpts}};

TEST(RouletteHash, RemoveMovesOnlyRemovedKeys) {
  std::mt19937_64 rng(3);
  auto keys = makeKeys(100000);
  for (const auto& [n, opts] : kConsistencyPools) {
    Pool p = makePool(n, rng);
    auto before = place(RouletteHash(p.tags, p.weights, opts), p, keys);

    Pool q;
    std::unordered_map<std::string, bool> removed;
    for (size_t i = 0; i < p.tags.size(); ++i) {
      if (i % std::min<size_t>(n, 100) == 1) {
        removed[p.tags[i]] = true;
      } else {
        q.tags.push_back(p.tags[i]);
        q.weights.push_back(p.weights[i]);
      }
    }
    auto after = place(RouletteHash(q.tags, q.weights, opts), q, keys);
    size_t moved = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (before[i] != after[i]) {
        ++moved;
        ASSERT_TRUE(removed.count(before[i])) << "n=" << n << " " << keys[i];
      } else {
        ASSERT_FALSE(removed.count(before[i])) << "n=" << n;
      }
    }
    EXPECT_GT(moved, 0) << "n=" << n;
  }
}

TEST(RouletteHash, AddMovesOnlyToAdded) {
  std::mt19937_64 rng(4);
  auto keys = makeKeys(100000);
  for (const auto& [n, opts] : kConsistencyPools) {
    Pool p = makePool(n, rng);
    auto before = place(RouletteHash(p.tags, p.weights, opts), p, keys);
    Pool q = p;
    for (size_t i = 0; i < std::max<size_t>(n / 100, 1); ++i) {
      q.tags.push_back(fmt::format("new{}:11211", i));
      q.weights.push_back(0.7);
    }
    auto after = place(RouletteHash(q.tags, q.weights, opts), q, keys);
    size_t moved = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (before[i] != after[i]) {
        ++moved;
        ASSERT_EQ(after[i].rfind("new", 0), 0) << "n=" << n << " " << keys[i];
      }
    }
    EXPECT_GT(moved, 0) << "n=" << n;
  }
}

TEST(RouletteHash, WeightChangesAreMonotone) {
  std::mt19937_64 rng(5);
  auto keys = makeKeys(100000);
  for (const auto& [n, opts] : kConsistencyPools) {
    Pool p = makePool(n, rng);
    RouletteHash h(p.tags, p.weights, opts);
    auto before = place(h, p, keys);

    std::vector<double> lower = p.weights, higher = p.weights;
    std::unordered_map<std::string, bool> changed;
    for (size_t i = 0; i < p.tags.size(); i += 50) {
      lower[i] *= 0.6;
      higher[i] *= 1.6;
      changed[p.tags[i]] = true;
    }
    auto down = place(RouletteHash(p.tags, lower, opts), p, keys);
    auto up = place(RouletteHash(p.tags, higher, opts), p, keys);
    size_t movedDown = 0, movedUp = 0;
    for (size_t i = 0; i < keys.size(); ++i) {
      if (before[i] != down[i]) {
        ++movedDown;
        ASSERT_TRUE(changed.count(before[i])) << "n=" << n << " " << keys[i];
      }
      if (before[i] != up[i]) {
        ++movedUp;
        ASSERT_TRUE(changed.count(up[i])) << "n=" << n << " " << keys[i];
      }
    }
    EXPECT_GT(movedDown, 0) << "n=" << n;
    EXPECT_GT(movedUp, 0) << "n=" << n;
  }
}

TEST(RouletteHash, ZeroWeightEqualsRemoval) {
  std::mt19937_64 rng(6);
  auto isas = supportedIsas();
  isas.push_back(Isa::kScalar);
  struct Case {
    size_t n;
    double scale;
    size_t keys;
  };
  // In the 20-host pool about half the walks exhaust kMaxLaps and take the
  // fallback.
  for (const Case& c : {Case{20, 65536, 2000}, Case{500, 64, 100000}}) {
    const size_t n = c.n;
    const auto keys = makeKeys(c.keys);
    const RouletteHash::Options opts{1, c.scale, 16};
    Pool p = makePool(n, rng);
    Pool zeroed = p;
    Pool removed;
    for (size_t i = 0; i < p.tags.size(); ++i) {
      if (i % 5 == 3) {
        zeroed.weights[i] = 0;
      } else {
        removed.tags.push_back(p.tags[i]);
        removed.weights.push_back(p.weights[i]);
      }
    }
    RouletteHash hz(zeroed.tags, zeroed.weights, opts);
    auto expected =
        place(RouletteHash(removed.tags, removed.weights, opts), removed, keys);
    for (Isa isa : isas) {
      for (size_t i = 0; i < keys.size(); ++i) {
        ASSERT_EQ(zeroed.tags[hz.lookup(keys[i], isa)], expected[i])
            << "n=" << n << " isa=" << int(isa) << " key=" << keys[i];
      }
    }
  }
}

// Zero-weight vnodes are not stored, so a mostly drained pool is laid out
// exactly like the pool without those hosts.
TEST(RouletteHash, DrainedPoolMatchesRemovedPool) {
  std::mt19937_64 rng(9);
  const auto keys = makeKeys(50000);
  Pool p = makePool(2000, rng);
  Pool drained = p;
  Pool removed;
  for (size_t i = 0; i < p.tags.size(); ++i) {
    if (i % 100 == 0) {
      removed.tags.push_back(p.tags[i]);
      removed.weights.push_back(p.weights[i]);
    } else {
      drained.weights[i] = 0;
    }
  }
  RouletteHash hd(drained.tags, drained.weights, kOpts);
  RouletteHash hr(removed.tags, removed.weights, kOpts);
  EXPECT_EQ(hd.memoryBytes(), hr.memoryBytes());
  EXPECT_EQ(place(hd, drained, keys), place(hr, removed, keys));
  auto isas = supportedIsas();
  isas.push_back(Isa::kScalar);
  for (Isa isa : isas) {
    for (size_t i = 0; i < 5000; ++i) {
      ASSERT_EQ(
          drained.tags[hd.lookup(keys[i], isa)],
          removed.tags[hr.lookup(keys[i], isa)])
          << "isa=" << int(isa) << " key=" << keys[i];
    }
  }
}

TEST(RouletteHash, SharesFollowWeights) {
  Pool p;
  for (size_t i = 0; i < 200; ++i) {
    p.tags.push_back(fmt::format("host{}", i));
    p.weights.push_back(i % 2 ? 3.0 : 1.0);
  }
  RouletteHash h(p.tags, p.weights, {8, 256, 16});
  auto keys = makeKeys(2000000);
  double light = 0, heavy = 0;
  for (auto& k : keys) {
    (h(k) % 2 ? heavy : light) += 1;
  }
  EXPECT_NEAR(heavy / light, 3.0, 0.1);
}

TEST(RouletteHash, SmallPoolSharesFollowWeights) {
  // Walks in small pools lap the ring many times, so shares are close to
  // exact.
  const auto keys = makeKeys(200000);
  for (size_t n : {2, 3, 5, 10}) {
    Pool p;
    double total = 0;
    for (size_t i = 0; i < n; ++i) {
      p.tags.push_back(fmt::format("host{}", i));
      p.weights.push_back(0.5 + 0.1 * i);
      total += p.weights.back();
    }
    RouletteHash h(p.tags, p.weights);
    std::vector<double> counts(n);
    for (auto& k : keys) {
      ++counts[h(k)];
    }
    for (size_t i = 0; i < n; ++i) {
      EXPECT_NEAR(counts[i] / keys.size(), p.weights[i] / total, 0.005)
          << "n=" << n << " host=" << i;
    }
  }
}

TEST(RouletteHash, CompactIndexDoesNotChangePlacement) {
  std::mt19937_64 rng(7);
  auto keys = makeKeys(100000);
  for (size_t n : {1, 17, 5000}) {
    Pool p = makePool(n, rng);
    RouletteHash compact(p.tags, p.weights, {2, 64, 16, true});
    RouletteHash full(p.tags, p.weights, {2, 64, 16, false});
    EXPECT_LT(compact.memoryBytes(), full.memoryBytes());
    EXPECT_EQ(place(compact, p, keys), place(full, p, keys)) << "n=" << n;
  }
}

TEST(RouletteHash, RejectsBadInput) {
  EXPECT_THROW(RouletteHash({}, {}), std::invalid_argument);
  EXPECT_THROW(RouletteHash({"a", "b"}, {1.0}), std::invalid_argument);
  EXPECT_THROW(RouletteHash({"a", "b", "a"}, {1, 1, 1}), std::invalid_argument);
  // Zero-weight destinations are not stored, but their tags are still
  // checked.
  EXPECT_THROW(RouletteHash({"a", "b", "a"}, {1, 1, 0}), std::invalid_argument);
  EXPECT_THROW(RouletteHash({"a"}, {-1.0}), std::invalid_argument);
  EXPECT_THROW(RouletteHash({"a"}, {std::nan("")}), std::invalid_argument);
  EXPECT_THROW(RouletteHash({"a"}, {1.0}, {1, 256, 21}), std::invalid_argument);
  RouletteHash h({"a"}, {1.0});
#if FOLLY_X64
  EXPECT_THROW(h.lookup("k", Isa::kNeon), std::invalid_argument);
#else
  EXPECT_THROW(h.lookup("k", Isa::kAvx2), std::invalid_argument);
#endif
#ifdef DISABLE_AVX512
  EXPECT_THROW(h.lookup("k", Isa::kAvx512), std::invalid_argument);
#endif
}

TEST(RouletteHash, AllZeroWeightsThrow) {
  EXPECT_THROW(RouletteHash({"a", "b", "c"}, {0, 0, 0}), std::invalid_argument);
  RouletteHash h({"a", "b", "c"}, {0, 1, 0});
  for (auto& k : makeKeys(100)) {
    EXPECT_EQ(h(k), 1);
  }
}

// With a single positive-weight destination operator() skips the walk; it must
// return what every walk returns.
TEST(RouletteHash, SoleDestinationMatchesWalk) {
  auto keys = makeKeys(2000);
  const std::vector<std::string> tags = {"a", "b", "c", "d", "e"};
  // 1e-9 is below scale / 2^24 and counts as zero.
  for (const auto& w : std::vector<std::vector<double>>{
           {0, 0, 0.3, 0, 0}, {1e-9, 0, 0, 0, 2}}) {
    const uint32_t sole = w[2] != 0 ? 2 : 4;
    RouletteHash h(tags, w, {3});
    for (auto& k : keys) {
      ASSERT_EQ(h(k), sole);
      ASSERT_EQ(h.lookup(k, Isa::kScalar), sole);
    }
  }
}

// Placement is a wire contract between clients: any change here remaps keys.
// Every code path must produce the same placement on every architecture.
uint64_t checksum(
    const Pool& p,
    RouletteHash::Options options,
    Isa isa,
    size_t numKeys) {
  RouletteHash h(p.tags, p.weights, options);
  uint64_t sum = 0;
  for (auto& k : makeKeys(numKeys)) {
    sum = sum * 1000003 + h.lookup(k, isa);
  }
  return sum;
}

uint64_t goldenChecksum(
    size_t n,
    size_t zeroEvery,
    RouletteHash::Options options,
    Isa isa,
    size_t numKeys = 10000) {
  Pool p;
  for (size_t i = 0; i < n; ++i) {
    p.tags.push_back(fmt::format("host{}", i));
    const bool zero = zeroEvery > 0 && i % zeroEvery == 7;
    p.weights.push_back(zero ? 0.0 : 0.25 + (i % 4) * 0.25);
  }
  return checksum(p, options, isa, numKeys);
}

TEST(RouletteHash, GoldenPlacement) {
  auto isas = supportedIsas();
  isas.push_back(Isa::kScalar);
  for (Isa isa : isas) {
    // Default options.
    EXPECT_EQ(goldenChecksum(1000, 0, {}, isa), 11752925662915558970ULL)
        << "isa=" << int(isa);
    // V > 1, a non-default scale and zero weights.
    EXPECT_EQ(goldenChecksum(1000, 10, {3, 64}, isa), 9231029808841317561ULL)
        << "isa=" << int(isa);
    // A replicated small ring; walks take dozens of laps.
    EXPECT_EQ(goldenChecksum(10, 0, {}, isa), 818469261273996328ULL)
        << "isa=" << int(isa);
    // About half the walks exhaust kMaxLaps and take the fallback.
    EXPECT_EQ(goldenChecksum(2, 0, {1, 4096}, isa), 9021064973998845803ULL)
        << "isa=" << int(isa);
    // An unreplicated ring (one copy).
    EXPECT_EQ(goldenChecksum(5000, 0, {}, isa), 5318406287801855760ULL)
        << "isa=" << int(isa);
    // A ring stored as 128 copies where most walks cross lap 256.
    EXPECT_EQ(
        goldenChecksum(40, 0, {1, 16384}, isa, 2000), 3920107358700533804ULL)
        << "isa=" << int(isa);
    // weight / scale * 2^24 is not an integer and is truncated.
    Pool p;
    for (size_t i = 0; i < 1000; ++i) {
      p.tags.push_back(fmt::format("host{}", i));
      p.weights.push_back(i % 2 ? 0.3 : 0.1);
    }
    EXPECT_EQ(checksum(p, {}, isa, 10000), 16388230779019558998ULL)
        << "isa=" << int(isa);
  }
}
