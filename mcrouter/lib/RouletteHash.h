/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <folly/Portability.h>
#include <folly/Range.h>

namespace facebook::memcache {

struct RouletteHashOptions {
  uint32_t vnodes{1};
  // A vnode accepts a walking key with probability weight / scale (at most
  // 1 - 2^-24, since thresholds are 24-bit), so a weight-1 vnode accepts 1 in
  // `scale` walks. Larger scale means longer walks and better balance.
  double scale{256};
  // Keys start at one of 2^latticeBits lattice points; 1 to 20.
  uint32_t latticeBits{16};
  // Store the lattice as 16-bit offsets; placement is the same either way.
  bool compactIndex{true};
};

/**
 * RouletteHash (RLH): weighted consistent hashing whose placement is a function
 * of the *set* of (tag, weight) destinations, independent of their order.
 *
 * Every destination owns `vnodes` points on a 64-bit ring, derived from its
 * tag. A key starts at its lattice point (top `latticeBits` of the key hash)
 * and walks clockwise, lapping the ring if needed. At vnode v in lap L it
 * stops iff
 *
 *   aes(lapSeed(L) ^ salt(v)) >> 8 < threshold(v)
 *   threshold(v) = min(floor(weight(v) / scale * 2^24), 2^24 - 1)
 *
 * and is routed to v's destination. Laps are counted at the ring's origin
 * (position 0): the walk starts in lap 0 at the key's lattice point and enters
 * the next lap each time it passes the origin, including before its first
 * vnode if the lattice point is past the last vnode. lapSeed(0) is the key
 * seed; see lapSeed() for later laps. aes() is
 * one AES round (SubBytes, then MixColumns) applied to a single 32-bit column.
 * The test value depends only on the key and the vnode, never on any weight or
 * on other vnodes. Hence:
 *  - A zero-weight vnode behaves exactly like a missing one, so removing a
 *    destination moves only its keys, and adding one moves keys only to it.
 *  - Lowering a weight only moves keys away from that destination; raising it
 *    only moves keys onto it.
 *  - Reordering the destination list changes nothing.
 * Within a walk, a vnode's expected share is exactly proportional to its
 * weight. The walk takes scale / mean weight steps on average; ring geometry
 * adds a structural imbalance of about
 * sqrt(mean weight / (2 * vnodes * scale)) to per-destination load.
 *
 * In small pools a walk laps the ring many times, which averages out ring
 * geometry, so small pools are balanced better than large ones. A walk gives
 * up after kMaxLaps laps, which only happens when the sum of weight / scale
 * over all vnodes is tiny. The key then goes to the first vnode at or after
 * its lattice point.
 *
 * Vnodes of zero-weight destinations (weight below scale / 2^24) are not
 * stored: they never accept, and laps count passes over the origin, not over
 * vnodes, so leaving them out does not change placement. Drained destinations
 * therefore cost nothing to walk or store. Tiny positive weights are a
 * misconfiguration: they make walks long without moving much load.
 *
 * All arithmetic is integer except computing thresholds from weights, so every
 * client computes identical placement on every ISA. The lattice size and scale
 * are part of the placement function; changing them remaps keys.
 *
 * Instances are immutable after construction and safe to share across threads.
 */
class RouletteHash {
 public:
  using Options = RouletteHashOptions;

  // kAvx512 is never returned by bestIsa(); it can only be requested
  // explicitly through lookup(), e.g. for benchmarks, and is compiled out
  // when DISABLE_AVX512 is defined.
  enum class Isa { kScalar, kAvx2, kAvx2Vaes, kAvx512, kNeon };

  /**
   * @param tags     Unique, stable destination identities (e.g. ip:port).
   * @param weights  Non-negative, parallel to `tags`, at least one positive.
   *                 Acceptance probability is weight / scale, at most
   *                 1 - 2^-24; weights below scale / 2^24 count as zero.
   * @throws std::invalid_argument on invalid input, including all weights
   *         being zero.
   * @throws std::runtime_error if bestIsa() is kScalar outside open-source
   *         builds, i.e. on an x86-64 CPU without AES-NI.
   */
  RouletteHash(
      const std::vector<std::string>& tags,
      const std::vector<double>& weights,
      Options options = Options());

  /** Index into `tags` of the destination for `key`. */
  uint32_t operator()(folly::StringPiece key) const {
    return soleDest_ != kNoSoleDest ? soleDest_ : lookup(key, isa_);
  }

  /**
   * Same as operator(), on a given code path; `isa` must be supported by this
   * CPU. Throws std::invalid_argument for an ISA of another architecture.
   */
  uint32_t lookup(folly::StringPiece key, Isa isa) const;

  size_t memoryBytes() const;

  /**
   * Code path operator() uses: kAvx2Vaes (256-bit VAES) or kAvx2 on x86-64,
   * kNeon on aarch64, or kScalar, the portable reference implementation, if
   * the CPU lacks the extensions those need. Never kAvx512.
   */
  static Isa bestIsa();

 private:
  // SIMD blocks are 16 vnodes, aligned within the stored ring, which is
  // padded with vnodes that never accept to a multiple of kPadding, so
  // walkAvx2Vaes can test two blocks per step.
  static constexpr uint32_t kBlock = 16;
  static constexpr uint32_t kPadding = 2 * kBlock;
  // Lap seeds are a fresh hash of the key seed for every kLapGroup laps,
  // xored with a per-lap constant that is zero for the first lap of a group.
  static constexpr uint32_t kLapGroup = 256;
  // A single weight-1 destination at scale 256 gives up with probability
  // e^-16. Must be a multiple of kLapGroup.
  static constexpr uint32_t kMaxLaps = 4096;
  static_assert((kLapGroup & (kLapGroup - 1)) == 0);
  static_assert(kMaxLaps % kLapGroup == 0);
  // Small rings are stored as copies_ copies, copy c holding salt ^
  // lapKey(c), so one SIMD pass covers copies_ laps instead of spending a
  // mostly-padding block on every lap. copies_ is the largest power of two
  // up to kLapGroup that keeps the stored ring within kMaxReplicatedEntries.
  static constexpr uint32_t kMaxReplicatedEntries = 8192;
  // Cold entries are 6 bytes: a 24-bit destination index (kFiller for
  // padding vnodes) and a 24-bit threshold; a vnode accepts iff
  // (hash >> 8) < threshold.
  static constexpr uint32_t kColdBytes = 6;
  static constexpr uint32_t kFiller = (1U << 24) - 1;
  static constexpr uint32_t kNoSoleDest = ~0U;

  struct Cold {
    uint32_t dest;
    uint32_t thresh;
  };

  // Builds the ring from each destination's tag hash and weight, storing only
  // the vnodes of destinations with a positive threshold.
  void build(
      const std::vector<uint64_t>& tagHashes,
      const std::vector<double>& weights);

  Cold coldAt(uint32_t i) const;
  void setCold(uint32_t i, Cold c);
  // First vnode at or after the key's lattice point, or realVnodes_ if there
  // is none and the walk passes the origin to reach vnode 0.
  uint32_t startOf(uint64_t keyHash) const;

  // Test salt of vnode i; see hot_ for the storage order.
  uint32_t saltAt(uint32_t i) const;

  static uint32_t lapKey(uint32_t lapInGroup);
  static uint32_t lapSeed(uint32_t seed, uint32_t lap);

  // Walks return the stored index of the accepting vnode, or `start` if the
  // walk exhausts kMaxLaps (every stored vnode can accept); `lap` is the lap
  // of the start vnode, 0 or 1.
  uint32_t walkScalar(uint32_t start, uint32_t lap, uint32_t seed) const;
#if FOLLY_X64
  __attribute__((target("avx2,aes,bmi"))) uint32_t
  walkAvx2(uint32_t start, uint32_t lap, uint32_t seed) const;
  __attribute__((target("avx2,aes,vaes,bmi"))) uint32_t
  walkAvx2Vaes(uint32_t start, uint32_t lap, uint32_t seed) const;
#ifndef DISABLE_AVX512
  __attribute__((target("avx512f,avx512bw,vaes,bmi"))) uint32_t
  walkAvx512(uint32_t start, uint32_t lap, uint32_t seed) const;
#endif
#elif FOLLY_AARCH64
  __attribute__((target("+aes"))) uint32_t
  walkNeon(uint32_t start, uint32_t lap, uint32_t seed) const;
#endif

  Options options_;
  Isa isa_;
  // The stored ring is copies_ copies of the realVnodes_ vnodes (copies_ is 1
  // or a power of two up to kLapGroup), padded to m_, a multiple of kPadding.
  uint32_t copies_{1};
  uint32_t m_{0};
  // Test salts in ring order. Each group of 4 vnodes is stored in inverse
  // ShiftRows byte order, so a 16-byte group fed to AESE/AESENC comes out
  // with every salt hashed within its own 32-bit column.
  std::vector<uint32_t> hot_;
  std::vector<uint8_t> cold_;
  // Largest hash any vnode accepts: a lane is a candidate iff
  // aes(...) <= candMax_, a necessary condition for acceptance.
  uint32_t candMax_{0};
  // The only destination with a positive threshold, which every walk ends
  // on, or kNoSoleDest.
  uint32_t soleDest_{kNoSoleDest};
  // First vnode at or after each lattice point b (realVnodes_ past the last
  // one), stored as an offset from b * realVnodes_ / 2^latticeBits; lattice32_
  // holds absolute indices, used only if an offset does not fit in 16 bits.
  std::vector<int16_t> lattice16_;
  std::vector<uint32_t> lattice32_;
  // Number of stored (positive-weight) vnodes per copy of the ring.
  uint32_t realVnodes_{0};
};

} // namespace facebook::memcache
