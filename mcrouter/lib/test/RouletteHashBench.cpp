/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

// Compares RouletteHash with mcrouter's WeightedCh3 / weighted furc hash:
// lookup cost, memory, load balance, and how many keys move (and whether they
// are allowed to) when destinations are reordered, removed, added or
// reweighted.

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <numeric>
#include <random>

#include <fmt/format.h>
#include <folly/Conv.h>
#include <folly/String.h>
#include <folly/init/Init.h>
#include <folly/lang/Hint.h>
#include <gflags/gflags.h>
#include <glog/logging.h>

#include "mcrouter/lib/RouletteHash.h"
#include "mcrouter/lib/WeightedCh3HashFunc.h"
#include "mcrouter/lib/fbi/WeightedFurcHash.h"

DEFINE_uint32(servers, 100000, "Number of destinations");
DEFINE_uint32(keys, 10000000, "Number of distinct shard keys");
DEFINE_string(
    algos,
    "wch3,rlh:1:256",
    "Comma-separated list of: wch3, wfurc, null (harness overhead), "
    "rlh:<vnodes>:<scale>[:<best|scalar|avx2|avx2vaes|avx512|neon>]");
DEFINE_string(
    weights,
    "ones",
    "ones | half | uniform:<lo>:<hi> | drained:<frac> (weight 0 with "
    "probability frac, else 1)");
DEFINE_bool(consistency, true, "Run consistency checks");
DEFINE_uint32(consistency_keys, 2000000, "Keys used for consistency checks");
DEFINE_uint32(churn, 1000, "Servers removed/added/reweighted per check");
DEFINE_uint64(seed, 1, "RNG seed");
DEFINE_bool(verify_simd, false, "Check rlh SIMD paths against the scalar path");
DEFINE_uint32(repeat, 1, "Timed passes over the key set");
DEFINE_bool(latency, false, "Report per-lookup latency percentiles");
DEFINE_uint32(
    pollute_lines,
    0,
    "Random 64B lines of a 1GB buffer touched before each lookup");

using facebook::memcache::RouletteHash;
using Clock = std::chrono::steady_clock;

namespace {

// Serialized timestamp counter read for per-lookup latency.
inline uint64_t ticks() {
#if defined(__x86_64__)
  _mm_lfence();
  const uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
#elif defined(__aarch64__)
  uint64_t t;
  asm volatile("isb; mrs %0, cntvct_el0; isb" : "=r"(t) : : "memory");
  return t;
#else
  return Clock::now().time_since_epoch().count();
#endif
}

struct Server {
  std::string tag;
  double weight;
};

struct Cluster {
  std::vector<Server> servers;
  std::vector<uint32_t> ids; // stable host identity, parallel to servers
};

std::string makeTag(uint32_t id) {
  return fmt::format(
      "2401:db00:{:x}:{:x}::{:x}:11211", id >> 16, id & 0xffff, id * 7919u);
}

std::vector<std::string> makeKeys(uint32_t n) {
  std::vector<std::string> keys;
  keys.reserve(n);
  for (uint32_t i = 0; i < n; ++i) {
    keys.push_back(fmt::format("shard:{}", i));
  }
  return keys;
}

double drawWeight(std::mt19937_64& rng) {
  if (FLAGS_weights == "ones") {
    return 1.0;
  }
  if (FLAGS_weights == "half") {
    return 0.5;
  }
  std::vector<std::string> parts;
  folly::split(':', FLAGS_weights, parts);
  if (parts.size() == 2 && parts[0] == "drained") {
    std::uniform_real_distribution<double> u(0, 1);
    return u(rng) < std::stod(parts[1]) ? 0.0 : 1.0;
  }
  CHECK(parts.size() == 3 && parts[0] == "uniform") << FLAGS_weights;
  std::uniform_real_distribution<double> d(
      std::stod(parts[1]), std::stod(parts[2]));
  return d(rng);
}

Cluster makeCluster(uint32_t n, std::mt19937_64& rng) {
  Cluster c;
  for (uint32_t i = 0; i < n; ++i) {
    c.servers.push_back({makeTag(i), drawWeight(rng)});
    c.ids.push_back(i);
  }
  return c;
}

struct AlgoSpec {
  std::string kind;
  uint32_t vnodes{1};
  uint32_t scale{256};
  std::string isa{"best"};

  std::string name() const {
    if (kind == "rlh") {
      return fmt::format("rlh-{} V={} S={}", isa, vnodes, scale);
    }
    return kind;
  }
};

AlgoSpec parseAlgo(const std::string& s) {
  std::vector<std::string> parts;
  folly::split(':', s, parts);
  AlgoSpec a{parts[0]};
  if (parts.size() > 1) {
    a.vnodes = folly::to<uint32_t>(parts[1]);
  }
  if (parts.size() > 2) {
    a.scale = folly::to<uint32_t>(parts[2]);
  }
  if (parts.size() > 3) {
    a.isa = parts[3];
  }
  return a;
}

RouletteHash::Isa parseIsa(const std::string& isa) {
  using Isa = RouletteHash::Isa;
  if (isa == "best") {
    return RouletteHash::bestIsa();
  }
  if (isa == "scalar") {
    return Isa::kScalar;
  }
  if (isa == "avx2") {
    return Isa::kAvx2;
  }
  if (isa == "avx2vaes") {
    return Isa::kAvx2Vaes;
  }
  if (isa == "avx512") {
    return Isa::kAvx512;
  }
  CHECK_EQ(isa, "neon");
  return Isa::kNeon;
}

// Builds the router for `algo` over `c` and passes it to `fn`. Routers return
// an index into c.servers.
template <class Fn>
void withRouter(const AlgoSpec& algo, const Cluster& c, Fn&& fn) {
  if (algo.kind == "null") {
    struct Null {
      uint32_t lookup(folly::StringPiece k) const {
        return uint32_t(k.size()) & 1;
      }
      size_t memoryBytes() const {
        return 0;
      }
    } r;
    fn(r);
  } else if (algo.kind == "wch3" || algo.kind == "wfurc") {
    struct Weighted {
      std::vector<double> w;
      bool furc{false};
      uint32_t lookup(folly::StringPiece k) const {
        return furc
            ? facebook::mcrouter::weightedFurcHash(k, w)
            : uint32_t(facebook::memcache::WeightedCh3HashFunc::hash(k, w));
      }
      size_t memoryBytes() const {
        return w.size() * sizeof(double);
      }
    } r;
    for (auto& s : c.servers) {
      r.w.push_back(s.weight);
    }
    r.furc = algo.kind == "wfurc";
    fn(r);
  } else if (algo.kind == "rlh") {
    struct Roulette {
      RouletteHash h;
      RouletteHash::Isa isa{RouletteHash::Isa::kScalar};
      // "best" goes through operator(), as production callers do.
      bool best{false};
      uint32_t lookup(folly::StringPiece k) const {
        return best ? h(k) : h.lookup(k, isa);
      }
      size_t memoryBytes() const {
        return h.memoryBytes();
      }
    };
    std::vector<std::string> tags;
    std::vector<double> weights;
    for (auto& s : c.servers) {
      tags.push_back(s.tag);
      weights.push_back(s.weight);
    }
    Roulette r{
        RouletteHash(tags, weights, {algo.vnodes, double(algo.scale)}),
        parseIsa(algo.isa),
        algo.isa == "best"};
    fn(r);
  } else {
    LOG(FATAL) << "unknown algo " << algo.kind;
  }
}

// Touches random lines of a large buffer to evict the router's data.
class CachePolluter {
 public:
  void operator()() {
    if (FLAGS_pollute_lines == 0) {
      return;
    }
    if (junk_.empty()) {
      junk_.resize((size_t{1} << 30) / sizeof(uint64_t), 1);
    }
    for (uint32_t l = 0; l < FLAGS_pollute_lines; ++l) {
      rng_ ^= rng_ << 13;
      rng_ ^= rng_ >> 7;
      rng_ ^= rng_ << 17;
      ++junk_[(rng_ % (junk_.size() / 8)) * 8];
    }
  }

 private:
  std::vector<uint64_t> junk_;
  uint64_t rng_{88172645463325252ULL};
};

struct RunResult {
  std::vector<uint32_t> hostOf; // host id per key
  double nsPerLookup{0};
  double p50{0}, p99{0}, p999{0};
  double buildMs{0};
  size_t memBytes{0};
};

RunResult run(
    const AlgoSpec& algo,
    const Cluster& c,
    const std::vector<std::string>& keys,
    size_t nkeys) {
  static CachePolluter pollute;
  RunResult res;
  const auto t0 = Clock::now();
  withRouter(algo, c, [&](const auto& router) {
    res.buildMs =
        std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    res.memBytes = router.memoryBytes();
    const bool full = nkeys == keys.size();
    const uint32_t passes = full ? FLAGS_repeat : 1;
    std::vector<uint32_t> idx(nkeys);
    std::vector<uint32_t> cycles(full && FLAGS_latency ? nkeys : 0);
    const auto t1 = Clock::now();
    const uint64_t tick1 = ticks();
    for (uint32_t p = 0; p < passes; ++p) {
      for (size_t i = 0; i < nkeys; ++i) {
        pollute();
        if (!cycles.empty()) {
          const uint64_t a = ticks();
          idx[i] = router.lookup(keys[i]);
          cycles[i] = uint32_t(ticks() - a);
        } else {
          idx[i] = router.lookup(keys[i]);
        }
      }
    }
    const uint64_t tick2 = ticks();
    const auto t2 = Clock::now();
    folly::compiler_must_not_elide(idx);
    const double ns = std::chrono::duration<double, std::nano>(t2 - t1).count();
    res.nsPerLookup = ns / (double(nkeys) * passes);
    if (!cycles.empty()) {
      const double nsPerTick = ns / double(tick2 - tick1);
      std::sort(cycles.begin(), cycles.end());
      res.p50 = cycles[nkeys / 2] * nsPerTick;
      res.p99 = cycles[nkeys * 99 / 100] * nsPerTick;
      res.p999 = cycles[nkeys * 999 / 1000] * nsPerTick;
    }
    res.hostOf.resize(nkeys);
    for (size_t i = 0; i < nkeys; ++i) {
      res.hostOf[i] = c.ids[idx[i]];
    }
  });
  return res;
}

void printBalance(const Cluster& c, const RunResult& r) {
  const uint32_t maxId = *std::max_element(c.ids.begin(), c.ids.end());
  std::vector<uint64_t> counts(maxId + 1);
  for (auto h : r.hostOf) {
    ++counts[h];
  }
  double wsum = 0;
  uint64_t onZeroWeight = 0;
  size_t zeroWeightServers = 0;
  for (size_t i = 0; i < c.servers.size(); ++i) {
    wsum += c.servers[i].weight;
    if (c.servers[i].weight == 0) {
      ++zeroWeightServers;
      onZeroWeight += counts[c.ids[i]];
    }
  }
  if (zeroWeightServers > 0) {
    fmt::print(
        "    zero-weight servers: {}, keys on them: {}\n",
        zeroWeightServers,
        onZeroWeight);
  }
  const double n = r.hostOf.size();
  double sum = 0, sumSq = 0, maxR = 0, minR = 1e9, poissonVar = 0;
  std::vector<double> ratios;
  // (weight, load / expected) for the per-decile bias line.
  std::vector<std::pair<double, double>> byWeight;
  for (size_t i = 0; i < c.servers.size(); ++i) {
    const double expected = n * c.servers[i].weight / wsum;
    if (expected <= 0) {
      continue;
    }
    const double ratio = counts[c.ids[i]] / expected;
    ratios.push_back(ratio);
    byWeight.emplace_back(c.servers[i].weight, ratio);
    sum += ratio;
    sumSq += ratio * ratio;
    maxR = std::max(maxR, ratio);
    minR = std::min(minR, ratio);
    poissonVar += 1.0 / expected;
  }
  const double m = ratios.size();
  const double mean = sum / m;
  const double var = sumSq / m - mean * mean;
  poissonVar /= m;
  std::sort(ratios.begin(), ratios.end());
  // Poisson noise from sampling keys is subtracted to estimate the imbalance
  // the hash itself adds.
  fmt::print(
      "    load/expected: stdev={:.4f} (poisson-only {:.4f}, structural~{:.4f}) "
      "min={:.3f} p0.1={:.3f} p99.9={:.3f} max={:.3f}\n",
      std::sqrt(var),
      std::sqrt(poissonVar),
      std::sqrt(std::max(0.0, var - poissonVar)),
      minR,
      ratios[size_t(m * 0.001)],
      ratios[size_t(m * 0.999)],
      maxR);

  // A correctly weighted scheme keeps this flat at 1.0.
  std::sort(byWeight.begin(), byWeight.end());
  if (byWeight.size() >= 10 &&
      byWeight.front().first != byWeight.back().first) {
    std::string line = "    mean load/expected by weight decile:";
    for (int d = 0; d < 10; ++d) {
      const size_t lo = byWeight.size() * d / 10;
      const size_t hi = byWeight.size() * (d + 1) / 10;
      double s = 0;
      for (size_t i = lo; i < hi; ++i) {
        s += byWeight[i].second;
      }
      line += fmt::format(" {:.3f}", s / (hi - lo));
    }
    fmt::print("{}\n", line);
  }
}

// Compares two placements. `allowed(oldHost, newHost)` says whether a key may
// move between those hosts under the change being tested. Returns the number of
// keys that moved when they were not allowed to.
template <class Allowed>
size_t compare(
    const char* what,
    const RunResult& before,
    const RunResult& after,
    double idealFrac,
    Allowed&& allowed) {
  size_t moved = 0, bad = 0;
  for (size_t i = 0; i < after.hostOf.size(); ++i) {
    const uint32_t a = before.hostOf[i], b = after.hostOf[i];
    if (a != b) {
      ++moved;
      bad += !allowed(a, b);
    }
  }
  const double n = after.hostOf.size();
  fmt::print(
      "    {:<22} moved={:.4f}% ideal={:.4f}% violations={} ({:.4f}%)\n",
      what,
      100.0 * moved / n,
      100.0 * idealFrac,
      bad,
      100.0 * bad / n);
  return bad;
}

double weightShare(const Cluster& c, const std::vector<uint8_t>& mask) {
  double sel = 0, all = 0;
  for (size_t i = 0; i < c.servers.size(); ++i) {
    all += c.servers[i].weight;
    if (mask[c.ids[i]]) {
      sel += c.servers[i].weight;
    }
  }
  return sel / all;
}

// Returns the total violations of every check except "all weights x0.5", where
// every key that moves counts as one by design.
size_t consistencyChecks(
    const AlgoSpec& algo,
    const Cluster& base,
    const std::vector<std::string>& keys,
    std::mt19937_64& rng) {
  const size_t nk = std::min<size_t>(FLAGS_consistency_keys, keys.size());
  const auto n = uint32_t(base.servers.size());
  const uint32_t churn = std::min(FLAGS_churn, n / 2);
  const RunResult ref = run(algo, base, keys, nk);
  size_t violations = 0;

  std::vector<uint32_t> perm(n);
  std::iota(perm.begin(), perm.end(), 0);
  std::shuffle(perm.begin(), perm.end(), rng);
  // The first `churn` hosts of `perm` are removed or reweighted below.
  std::vector<uint8_t> picked(n + churn, 0);
  for (uint32_t i = 0; i < churn; ++i) {
    picked[base.ids[perm[i]]] = 1;
  }

  {
    Cluster c;
    for (auto p : perm) {
      c.servers.push_back(base.servers[p]);
      c.ids.push_back(base.ids[p]);
    }
    violations += compare(
        "shuffle order", ref, run(algo, c, keys, nk), 0, [](auto, auto) {
          return false;
        });
  }
  {
    Cluster c;
    for (uint32_t i = 0; i < n; ++i) {
      if (!picked[base.ids[i]]) {
        c.servers.push_back(base.servers[i]);
        c.ids.push_back(base.ids[i]);
      }
    }
    violations += compare(
        "remove servers",
        ref,
        run(algo, c, keys, nk),
        weightShare(base, picked),
        [&](uint32_t a, uint32_t) { return picked[a] != 0; });
  }
  {
    Cluster c = base;
    std::vector<uint8_t> added(n + churn, 0);
    for (uint32_t i = 0; i < churn; ++i) {
      c.servers.push_back({makeTag(n + i), drawWeight(rng)});
      c.ids.push_back(n + i);
      added[n + i] = 1;
    }
    violations += compare(
        "add servers",
        ref,
        run(algo, c, keys, nk),
        weightShare(c, added),
        [&](uint32_t, uint32_t b) { return added[b] != 0; });
  }
  {
    Cluster c = base;
    double wsum = 0, delta = 0;
    for (auto& s : c.servers) {
      wsum += s.weight;
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (picked[c.ids[i]]) {
        delta += c.servers[i].weight * 0.3;
        c.servers[i].weight *= 0.7;
      }
    }
    violations += compare(
        "weight x0.7",
        ref,
        run(algo, c, keys, nk),
        delta / wsum,
        [&](uint32_t a, uint32_t) { return picked[a] != 0; });
  }
  {
    Cluster c = base;
    for (uint32_t i = 0; i < n; ++i) {
      c.servers[i].weight *= 0.5;
    }
    const RunResult half = run(algo, c, keys, nk);
    compare("all weights x0.5", ref, half, 0, [](auto, auto) { return false; });
    double wsum = 0, delta = 0;
    for (auto& s : c.servers) {
      wsum += s.weight;
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (picked[c.ids[i]]) {
        delta += c.servers[i].weight * 0.5;
        c.servers[i].weight *= 1.5;
      }
    }
    violations += compare(
        "weight x1.5 (from x0.5)",
        half,
        run(algo, c, keys, nk),
        delta / wsum,
        [&](uint32_t, uint32_t b) { return picked[b] != 0; });
  }
  return violations;
}

} // namespace

int main(int argc, char** argv) {
  folly::Init init(&argc, &argv);
  std::mt19937_64 rng(FLAGS_seed);
  const Cluster cluster = makeCluster(FLAGS_servers, rng);
  const auto keys = makeKeys(FLAGS_keys);
  fmt::print(
      "servers={} keys={} weights={}\n",
      FLAGS_servers,
      FLAGS_keys,
      FLAGS_weights);

  std::vector<std::string> algos;
  folly::split(',', FLAGS_algos, algos);
  size_t failures = 0;
  for (auto& s : algos) {
    const AlgoSpec algo = parseAlgo(s);
    const RunResult r = run(algo, cluster, keys, keys.size());
    fmt::print(
        "{:<24} {:7.1f} ns/lookup  mem={:7.2f} MB  build={:7.1f} ms\n",
        algo.name(),
        r.nsPerLookup,
        r.memBytes / 1048576.0,
        r.buildMs);
    if (FLAGS_latency) {
      fmt::print(
          "    latency incl. timer: p50={:.0f}ns p99={:.0f}ns p99.9={:.0f}ns\n",
          r.p50,
          r.p99,
          r.p999);
    }
    if (algo.kind == "null") {
      continue;
    }
    printBalance(cluster, r);
    if (FLAGS_verify_simd && algo.kind == "rlh" && algo.isa != "scalar") {
      AlgoSpec scalar = algo;
      scalar.isa = "scalar";
      const RunResult rs = run(scalar, cluster, keys, keys.size());
      size_t diff = 0;
      for (size_t i = 0; i < keys.size(); ++i) {
        diff += rs.hostOf[i] != r.hostOf[i];
      }
      fmt::print("    simd vs scalar mismatches: {}\n", diff);
      failures += diff;
    }
    if (FLAGS_consistency) {
      std::mt19937_64 crng(FLAGS_seed + 1);
      const size_t violations = consistencyChecks(algo, cluster, keys, crng);
      // Other algorithms are expected to have violations.
      if (algo.kind == "rlh") {
        failures += violations;
      }
    }
    std::fflush(stdout);
  }
  if (failures != 0) {
    fmt::print("FAILED: {} rlh SIMD mismatches or violations\n", failures);
    return 1;
  }
  return 0;
}
