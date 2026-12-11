/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include "mcrouter/lib/RouletteHash.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

#include <fmt/format.h>
#include <folly/CpuId.h>

#if FOLLY_X64
#include <immintrin.h>
#elif FOLLY_AARCH64
#include <arm_neon.h>
#if defined(__linux__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif
#endif

// The default fbcode platforms build with -march=haswell on x86-64 and
// armv9-a+crypto on aarch64, so a SIMD path is always available there and the
// scalar walk, the reference implementation for tests, is never used;
// -march=haswell does not imply AES-NI, so the constructor checks it at
// runtime. Open-source builds keep the scalar walk as a fallback.
#ifndef MCROUTER_OSS_BUILD
#if FOLLY_X64 && !(defined(__AVX2__) && defined(__BMI__))
#error "RouletteHash requires AVX2 and BMI (-march=haswell or newer)"
#elif FOLLY_AARCH64 && !defined(__ARM_FEATURE_AES)
#error "RouletteHash requires the Armv8 AES extension"
#elif !FOLLY_X64 && !FOLLY_AARCH64
#error "RouletteHash supports only x86-64 and aarch64"
#endif
#endif

#include "mcrouter/lib/fbi/hash.h"

namespace facebook::memcache {

namespace {

constexpr uint64_t kGolden64 = 0x9e3779b97f4a7c15ULL;
constexpr uint32_t kGolden32 = 0x9e3779b9U;
constexpr uint32_t kKeySeed = 0x5eed1234;
constexpr uint32_t kTagSeed = 0x7a65eed1;

uint64_t fmix64(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

constexpr uint32_t fmix32(uint32_t h) {
  h ^= h >> 16;
  h *= 0x85ebca6bU;
  h ^= h >> 13;
  h *= 0xc2b2ae35U;
  h ^= h >> 16;
  return h;
}

// clang-format off
constexpr uint8_t kSbox[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};
// clang-format on

// Inverse ShiftRows on a 16-byte AES state (byte 4c + r is row r, column c).
// AESE/AESENC apply ShiftRows after SubBytes; feeding them a pre-permuted
// state cancels it, so every 32-bit column is hashed on its own.
constexpr uint8_t kInvShiftRows[16] =
    {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};

uint32_t xtime(uint32_t b) {
  return ((b << 1) ^ ((b >> 7) * 0x1b)) & 0xff;
}

// One AES round on a single 32-bit column: SubBytes, then MixColumns. Byte i
// (little-endian) is row i. This is the reference the SIMD paths match.
uint32_t aesColumn(uint32_t x) {
  const uint32_t s0 = kSbox[x & 0xff], s1 = kSbox[(x >> 8) & 0xff],
                 s2 = kSbox[(x >> 16) & 0xff], s3 = kSbox[x >> 24];
  const uint32_t t0 = xtime(s0), t1 = xtime(s1), t2 = xtime(s2), t3 = xtime(s3);
  return (t0 ^ t1 ^ s1 ^ s2 ^ s3) | (s0 ^ t1 ^ t2 ^ s2 ^ s3) << 8 |
      (s0 ^ s1 ^ t2 ^ t3 ^ s3) << 16 | (t0 ^ s0 ^ s1 ^ s2 ^ t3) << 24;
}

// 24-bit acceptance threshold: accept iff (hash >> 8) < threshold.
uint32_t threshold(double weight, double scale) {
  const double p = weight / scale;
  if (!(p > 0)) {
    return 0;
  }
  if (p >= 1) {
    return (1U << 24) - 1;
  }
  return uint32_t(p * 16777216.0);
}

} // namespace

RouletteHash::RouletteHash(
    const std::vector<std::string>& tags,
    const std::vector<double>& weights,
    Options options)
    : options_(options), isa_(bestIsa()) {
#ifndef MCROUTER_OSS_BUILD
  if (isa_ == Isa::kScalar) {
    throw std::runtime_error("RouletteHash requires AES-NI");
  }
#endif
  if (tags.empty() || tags.size() != weights.size()) {
    throw std::invalid_argument("tags/weights must be non-empty and parallel");
  }
  if (options.vnodes == 0 || options.latticeBits == 0 ||
      options.latticeBits > 20 || !(options.scale > 0)) {
    throw std::invalid_argument("invalid RouletteHash options");
  }
  if (uint64_t(tags.size()) * options.vnodes >= (uint64_t{1} << 31) ||
      tags.size() >= kFiller) {
    throw std::invalid_argument("too many vnodes or destinations");
  }

  std::vector<uint64_t> tagHashes;
  tagHashes.reserve(tags.size());
  for (const auto& tag : tags) {
    tagHashes.push_back(murmur_hash_64A(tag.data(), tag.size(), kTagSeed));
  }
  // Every destination's vnodes are derived from its tag hash, so tag hashes
  // must be unique (over all tags, including zero-weight ones). This rejects
  // duplicate tags and, in principle, 64-bit hash collisions.
  std::vector<std::pair<uint64_t, uint32_t>> byHash;
  byHash.reserve(tags.size());
  for (uint32_t d = 0; d < tags.size(); ++d) {
    byHash.emplace_back(tagHashes[d], d);
  }
  std::sort(byHash.begin(), byHash.end());
  for (size_t i = 1; i < byHash.size(); ++i) {
    if (byHash[i].first == byHash[i - 1].first) {
      const auto& a = tags[byHash[i - 1].second];
      const auto& b = tags[byHash[i].second];
      throw std::invalid_argument(
          a == b ? fmt::format("duplicate tag '{}'", a)
                 : fmt::format("tags '{}' and '{}' have the same hash", a, b));
    }
  }
  build(tagHashes, weights);
}

void RouletteHash::build(
    const std::vector<uint64_t>& tagHashes,
    const std::vector<double>& weights) {
  std::vector<uint32_t> thresh(weights.size());
  uint32_t maxThresh = 0;
  uint32_t positive = 0;
  soleDest_ = kNoSoleDest;
  for (uint32_t d = 0; d < weights.size(); ++d) {
    if (!(weights[d] >= 0) || std::isinf(weights[d])) {
      throw std::invalid_argument("weights must be finite and non-negative");
    }
    thresh[d] = threshold(weights[d], options_.scale);
    if (thresh[d] != 0) {
      ++positive;
      soleDest_ = d;
      maxThresh = std::max(maxThresh, thresh[d]);
    }
  }
  if (positive == 0) {
    throw std::invalid_argument("at least one weight must be positive");
  }
  if (positive > 1) {
    soleDest_ = kNoSoleDest;
  }
  // (h >> 8) < thresh implies h <= (maxThresh << 8) - 1.
  candMax_ = (maxThresh << 8) - 1;

  struct V {
    uint64_t pos;
    uint64_t tagHash;
    uint32_t dest;
  };
  std::vector<V> vs;
  vs.reserve(size_t(positive) * options_.vnodes);
  for (uint32_t d = 0; d < tagHashes.size(); ++d) {
    if (thresh[d] == 0) {
      continue;
    }
    for (uint32_t r = 0; r < options_.vnodes; ++r) {
      vs.push_back(
          {fmix64(tagHashes[d] + (r + 1) * kGolden64), tagHashes[d], d});
    }
  }
  // Tag hashes are unique, so ties on position are broken deterministically
  // and the order never depends on input order.
  std::sort(vs.begin(), vs.end(), [](const V& a, const V& b) {
    return a.pos != b.pos ? a.pos < b.pos : a.tagHash < b.tagHash;
  });

  const uint32_t real = uint32_t(vs.size());
  realVnodes_ = real;
  copies_ = kLapGroup;
  while (copies_ > 1 && uint64_t(copies_) * real > kMaxReplicatedEntries) {
    copies_ /= 2;
  }
  const uint32_t stored = copies_ * real;
  m_ = (stored + kPadding - 1) / kPadding * kPadding;
  std::vector<uint32_t> salts(m_);
  // Two spare bytes let coldAt() read every entry with one 8-byte load.
  cold_.assign(size_t(m_) * kColdBytes + 2, 0);
  for (uint32_t i = 0; i < m_; ++i) {
    if (i < stored) {
      const auto& v = vs[i % real];
      salts[i] = uint32_t(fmix64(v.pos ^ kGolden64)) ^ lapKey(i / real);
      setCold(i, {v.dest, thresh[v.dest]});
    } else {
      salts[i] = 0;
      setCold(i, {kFiller, 0});
    }
  }
  hot_.assign(m_, 0);
  const auto* in = reinterpret_cast<const uint8_t*>(salts.data());
  auto* out = reinterpret_cast<uint8_t*>(hot_.data());
  for (size_t g = 0; g < hot_.size() * 4; g += 16) {
    for (size_t k = 0; k < 16; ++k) {
      out[g + k] = in[g + kInvShiftRows[k]];
    }
  }

  const uint32_t shift = 64 - options_.latticeBits;
  const size_t points = size_t{1} << options_.latticeBits;
  std::vector<uint32_t> firsts(points);
  bool fits16 = true;
  uint32_t i = 0;
  for (size_t b = 0; b < points; ++b) {
    while (i < real && vs[i].pos < (uint64_t(b) << shift)) {
      ++i;
    }
    // May equal `real`; see startOf().
    firsts[b] = i;
    const int64_t offset = int64_t(firsts[b]) -
        int64_t((uint64_t(b) * real) >> options_.latticeBits);
    fits16 &= offset >= std::numeric_limits<int16_t>::min() &&
        offset <= std::numeric_limits<int16_t>::max();
  }
  lattice16_.clear();
  lattice32_.clear();
  if (options_.compactIndex && fits16) {
    lattice16_.resize(points);
    for (size_t b = 0; b < points; ++b) {
      lattice16_[b] = int16_t(
          int64_t(firsts[b]) -
          int64_t((uint64_t(b) * real) >> options_.latticeBits));
    }
  } else {
    lattice32_ = std::move(firsts);
  }
}

RouletteHash::Cold RouletteHash::coldAt(uint32_t i) const {
  uint64_t v;
  std::memcpy(&v, &cold_[size_t(i) * kColdBytes], sizeof(v));
  return {uint32_t(v) & kFiller, uint32_t(v >> 24) & kFiller};
}

void RouletteHash::setCold(uint32_t i, Cold c) {
  const uint64_t v = uint64_t(c.dest) | uint64_t(c.thresh) << 24;
  std::memcpy(&cold_[size_t(i) * kColdBytes], &v, kColdBytes);
}

uint32_t RouletteHash::startOf(uint64_t keyHash) const {
  const uint64_t b = keyHash >> (64 - options_.latticeBits);
  return !lattice32_.empty()
      ? lattice32_[b]
      : uint32_t(
            int64_t((b * realVnodes_) >> options_.latticeBits) + lattice16_[b]);
}

size_t RouletteHash::memoryBytes() const {
  return hot_.size() * sizeof(uint32_t) + cold_.size() +
      lattice16_.size() * sizeof(int16_t) +
      lattice32_.size() * sizeof(uint32_t);
}

uint32_t RouletteHash::saltAt(uint32_t i) const {
  // Row r of column c sits at byte 4 * ((c + r) % 4) + r of its group.
  const auto* g = reinterpret_cast<const uint8_t*>(&hot_[i & ~3U]);
  const uint32_t c = i & 3;
  uint32_t salt = 0;
  for (uint32_t r = 0; r < 4; ++r) {
    salt |= uint32_t(g[4 * ((c + r) & 3) + r]) << (8 * r);
  }
  return salt;
}

RouletteHash::Isa RouletteHash::bestIsa() {
  static const Isa kIsa = [] {
#if FOLLY_AARCH64 && defined(__ARM_FEATURE_AES)
    return Isa::kNeon;
#else
#if FOLLY_X64
    const folly::CpuId cpu;
    // kAvx512 is never selected: some deployments (e.g. HHVM, whose BOLT step
    // uses -trap-avx512) trap on AVX-512 instructions, and 512-bit
    // instructions can lower the core clock on some Intel CPUs. Its speed has
    // not been measured on those CPUs yet.
    if (cpu.aes() && cpu.bmi1() && cpu.avx2()) {
      return cpu.vaes() ? Isa::kAvx2Vaes : Isa::kAvx2;
    }
#elif FOLLY_AARCH64 && defined(__linux__)
    if (getauxval(AT_HWCAP) & HWCAP_AES) {
      return Isa::kNeon;
    }
#endif
    return Isa::kScalar;
#endif
  }();
  return kIsa;
}

uint32_t RouletteHash::lookup(folly::StringPiece key, Isa isa) const {
  const uint64_t kh = murmur_hash_64A(key.data(), key.size(), kKeySeed);
  uint32_t start = startOf(kh);
  const uint32_t lap = start == realVnodes_ ? 1 : 0;
  if (lap != 0) {
    start = 0;
  }
  const uint32_t seed = uint32_t(kh);
  switch (isa) {
#if FOLLY_X64
#ifndef DISABLE_AVX512
    case Isa::kAvx512:
      return coldAt(walkAvx512(start, lap, seed)).dest;
#endif
    case Isa::kAvx2:
      return coldAt(walkAvx2(start, lap, seed)).dest;
    case Isa::kAvx2Vaes:
      return coldAt(walkAvx2Vaes(start, lap, seed)).dest;
#elif FOLLY_AARCH64
    case Isa::kNeon:
      return coldAt(walkNeon(start, lap, seed)).dest;
#endif
    case Isa::kScalar:
      return coldAt(walkScalar(start, lap, seed)).dest;
      // Code paths of other architectures, or compiled out.
#if !FOLLY_X64
    case Isa::kAvx2:
    case Isa::kAvx2Vaes:
#endif
#if !FOLLY_X64 || defined(DISABLE_AVX512)
    case Isa::kAvx512:
#endif
#if !FOLLY_AARCH64
    case Isa::kNeon:
#endif
      break;
  }
  throw std::invalid_argument("ISA not supported by this build");
}

// Lap keys are linear over xor (lapKey(a ^ b) == lapKey(a) ^ lapKey(b)), so
// for any power-of-two copies_, laps p * copies_ + c share the pass seed
// lapSeed(seed, p * copies_) and differ only by the stored lapKey(c).
uint32_t RouletteHash::lapKey(uint32_t lapInGroup) {
  static constexpr auto kBasis = [] {
    std::array<uint32_t, 8> b{};
    for (uint32_t i = 0; i < b.size(); ++i) {
      b[i] = fmix32((i + 1) * kGolden32 ^ kKeySeed);
    }
    return b;
  }();
  static_assert(kLapGroup <= (1U << kBasis.size()));
  uint32_t k = 0;
  for (uint32_t i = 0; lapInGroup != 0; ++i, lapInGroup >>= 1) {
    k ^= (lapInGroup & 1) ? kBasis[i] : 0;
  }
  return k;
}

uint32_t RouletteHash::lapSeed(uint32_t seed, uint32_t lap) {
  const uint32_t group = lap / kLapGroup;
  return (group == 0 ? seed : fmix32(seed + group * kGolden32)) ^
      lapKey(lap % kLapGroup);
}

// The reference walk follows the definition directly, on the first stored
// copy of the ring, whose salts are unmodified since lapKey(0) == 0.
uint32_t RouletteHash::walkScalar(uint32_t start, uint32_t lap, uint32_t seed)
    const {
  uint32_t i = start;
  for (; lap < kMaxLaps; ++lap, i = 0) {
    const uint32_t s = lapSeed(seed, lap);
    for (; i < realVnodes_; ++i) {
      if ((aesColumn(s ^ saltAt(i)) >> 8) < coldAt(i).thresh) {
        return i;
      }
    }
  }
  return start;
}

// The SIMD walks make passes over the stored ring, testing aligned 16-vnode
// blocks and starting with the block that holds the start vnode's copy for
// its lap, with earlier lanes masked off. Pass p covers laps p * copies_
// through p * copies_ + copies_ - 1: copy c of a replicated ring holds salt ^
// lapKey(c), so the pass seed is lapSeed(seed, p * copies_). A lane is a
// candidate if its hash is <= candMax_, which every accepting vnode satisfies;
// candidates are checked exactly in ring order, so the first exact hit is the
// vnode walkScalar returns (possibly in another copy, with the same
// destination). The seed is the same in every column, so xoring it commutes
// with the stored byte permutation.

#if FOLLY_X64

#ifndef DISABLE_AVX512
uint32_t RouletteHash::walkAvx512(uint32_t start, uint32_t lap, uint32_t seed)
    const {
  const __m512i limit = _mm512_set1_epi32(int(candMax_));
  const uint32_t pos = lap % copies_ * realVnodes_ + start;
  uint32_t i = pos & ~(kBlock - 1);
  uint32_t mask = ~0U << (pos - i);
  for (uint32_t pass = lap / copies_; pass < kMaxLaps / copies_;
       ++pass, i = 0) {
    const __m512i sv = _mm512_set1_epi32(int(lapSeed(seed, pass * copies_)));
    for (; i < m_; i += kBlock, mask = ~0U) {
      const __m512i h = _mm512_aesenc_epi128(
          _mm512_xor_si512(sv, _mm512_loadu_si512(&hot_[i])),
          _mm512_setzero_si512());
      uint32_t cand = _mm512_cmple_epu32_mask(h, limit) & mask;
      if (cand) {
        alignas(64) uint32_t hv[kBlock];
        _mm512_store_si512(hv, h);
        do {
          const uint32_t lane = _tzcnt_u32(cand);
          if ((hv[lane] >> 8) < coldAt(i + lane).thresh) {
            return i + lane;
          }
          cand &= cand - 1;
        } while (cand);
      }
    }
  }
  return start;
}
#endif

uint32_t RouletteHash::walkAvx2(uint32_t start, uint32_t lap, uint32_t seed)
    const {
  const __m128i limit = _mm_set1_epi32(int(candMax_));
  const uint32_t pos = lap % copies_ * realVnodes_ + start;
  uint32_t i = pos & ~(kBlock - 1);
  uint32_t mask = ~0U << (pos - i);
  for (uint32_t pass = lap / copies_; pass < kMaxLaps / copies_;
       ++pass, i = 0) {
    const __m128i sv = _mm_set1_epi32(int(lapSeed(seed, pass * copies_)));
    for (; i < m_; i += kBlock, mask = ~0U) {
      const auto* p = reinterpret_cast<const __m128i*>(&hot_[i]);
      __m128i h[4];
      for (uint32_t q = 0; q < 4; ++q) {
        h[q] = _mm_aesenc_si128(
            _mm_xor_si128(sv, _mm_loadu_si128(p + q)), _mm_setzero_si128());
      }
      // Most blocks hold no candidate; test the lane-wise minimum first.
      const __m128i lo =
          _mm_min_epu32(_mm_min_epu32(h[0], h[1]), _mm_min_epu32(h[2], h[3]));
      if (!_mm_movemask_ps(_mm_castsi128_ps(
              _mm_cmpeq_epi32(_mm_min_epu32(lo, limit), lo)))) {
        continue;
      }
      alignas(16) uint32_t hv[kBlock];
      uint32_t cand = 0;
      for (uint32_t q = 0; q < 4; ++q) {
        _mm_store_si128(reinterpret_cast<__m128i*>(&hv[4 * q]), h[q]);
        // Unsigned h <= limit.
        cand |= uint32_t(_mm_movemask_ps(_mm_castsi128_ps(
                    _mm_cmpeq_epi32(_mm_min_epu32(h[q], limit), h[q]))))
            << (4 * q);
      }
      cand &= mask;
      while (cand) {
        const uint32_t lane = _tzcnt_u32(cand);
        if ((hv[lane] >> 8) < coldAt(i + lane).thresh) {
          return i + lane;
        }
        cand &= cand - 1;
      }
    }
  }
  return start;
}

uint32_t RouletteHash::walkAvx2Vaes(uint32_t start, uint32_t lap, uint32_t seed)
    const {
  // Two blocks per step: one minimum and one branch for 32 vnodes.
  constexpr uint32_t kStep = 2 * kBlock;
  static_assert(kPadding % kStep == 0);
  const __m256i limit = _mm256_set1_epi32(int(candMax_));
  const uint32_t pos = lap % copies_ * realVnodes_ + start;
  uint32_t i = pos & ~(kStep - 1);
  uint32_t mask = ~0U << (pos - i);
  for (uint32_t pass = lap / copies_; pass < kMaxLaps / copies_;
       ++pass, i = 0) {
    const __m256i sv = _mm256_set1_epi32(int(lapSeed(seed, pass * copies_)));
    for (; i < m_; i += kStep, mask = ~0U) {
      const auto* p = reinterpret_cast<const __m256i*>(&hot_[i]);
      __m256i h[4];
      for (uint32_t q = 0; q < 4; ++q) {
        h[q] = _mm256_aesenc_epi128(
            _mm256_xor_si256(sv, _mm256_loadu_si256(p + q)),
            _mm256_setzero_si256());
      }
      const __m256i lo = _mm256_min_epu32(
          _mm256_min_epu32(h[0], h[1]), _mm256_min_epu32(h[2], h[3]));
      if (!_mm256_movemask_ps(_mm256_castsi256_ps(
              _mm256_cmpeq_epi32(_mm256_min_epu32(lo, limit), lo)))) {
        continue;
      }
      alignas(32) uint32_t hv[kStep];
      uint32_t cand = 0;
      for (uint32_t q = 0; q < 4; ++q) {
        _mm256_store_si256(reinterpret_cast<__m256i*>(&hv[8 * q]), h[q]);
        cand |= uint32_t(_mm256_movemask_ps(_mm256_castsi256_ps(
                    _mm256_cmpeq_epi32(_mm256_min_epu32(h[q], limit), h[q]))))
            << (8 * q);
      }
      cand &= mask;
      while (cand) {
        const uint32_t lane = _tzcnt_u32(cand);
        if ((hv[lane] >> 8) < coldAt(i + lane).thresh) {
          return i + lane;
        }
        cand &= cand - 1;
      }
    }
  }
  return start;
}

#elif FOLLY_AARCH64

uint32_t RouletteHash::walkNeon(uint32_t start, uint32_t lap, uint32_t seed)
    const {
  const uint32x4_t limit = vdupq_n_u32(candMax_);
  const uint32_t pos = lap % copies_ * realVnodes_ + start;
  uint32_t i = pos & ~(kBlock - 1);
  uint64_t mask = ~uint64_t{0} << (4 * (pos - i));
  for (uint32_t pass = lap / copies_; pass < kMaxLaps / copies_;
       ++pass, i = 0) {
    // AESE xors its key before SubBytes.
    const uint8x16_t sv =
        vreinterpretq_u8_u32(vdupq_n_u32(lapSeed(seed, pass * copies_)));
    for (; i < m_; i += kBlock, mask = ~uint64_t{0}) {
      uint32x4_t h[4];
      uint32x4_t cand[4];
      for (uint32_t q = 0; q < 4; ++q) {
        h[q] = vreinterpretq_u32_u8(vaesmcq_u8(
            vaeseq_u8(vreinterpretq_u8_u32(vld1q_u32(&hot_[i + 4 * q])), sv)));
        cand[q] = vcleq_u32(h[q], limit);
      }
      const uint8x16_t bytes = vcombine_u8(
          vmovn_u16(vcombine_u16(vmovn_u32(cand[0]), vmovn_u32(cand[1]))),
          vmovn_u16(vcombine_u16(vmovn_u32(cand[2]), vmovn_u32(cand[3]))));
      // 4 mask bits per lane, in lane order.
      uint64_t bits =
          mask &
          vget_lane_u64(
              vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(bytes), 4)),
              0);
      if (bits) {
        alignas(16) uint32_t hv[kBlock];
        for (uint32_t q = 0; q < 4; ++q) {
          vst1q_u32(&hv[4 * q], h[q]);
        }
        do {
          const uint32_t lane = __builtin_ctzll(bits) >> 2;
          if ((hv[lane] >> 8) < coldAt(i + lane).thresh) {
            return i + lane;
          }
          bits &= ~(uint64_t{0xf} << (4 * lane));
        } while (bits);
      }
    }
  }
  return start;
}

#endif

} // namespace facebook::memcache
