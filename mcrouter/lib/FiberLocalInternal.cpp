/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#include <mcrouter/lib/FiberLocalInternal.h>

#include <algorithm>
#include <atomic>

#include <folly/Portability.h>

namespace facebook::mcrouter::detail {
namespace {

static std::atomic<bool> gFinalized{false};
static size_t gNextOffset = 0;
static size_t gMaxAlign = alignof(size_t);
static_assert(alignof(size_t) == sizeof(size_t), "");
// Mutex used to serialize FlsRegistry::registerFls() and
// FlsRegistry::finalize()
static std::mutex gFlsRegistryFinalizeMutex;

struct FlsEntry {
  FlsEntry(
      size_t off,
      detail::FlsRegistry::Constructor c,
      detail::FlsRegistry::Destructor d)
      : offset(off), constructor(c), destructor(d) {}

  size_t offset;
  detail::FlsRegistry::Constructor constructor;
  detail::FlsRegistry::Destructor destructor;
};

using FlsEntryListPtr = std::shared_ptr<std::vector<FlsEntry>>;

static const FlsEntryListPtr& flsEntries() {
  // NOTE: a function-static shared_ptr has the following benefits:
  // 1. Eliminate initialization ordering problems. 'entires' will be
  //    initialized on the first call to flsEntries().
  // 2. The shared_ptr allows us to keep the underlying vector alive even while
  //    the main thread is shutting down by storing a copy of the shared_ptr in
  //    each set of thread locals we allocate.
  static auto entries =
      std::make_shared<typename FlsEntryListPtr::element_type>();
  return entries;
}

FlsEntryListPtr& blockEntries(void* memory) {
  return *reinterpret_cast<FlsEntryListPtr*>(
      static_cast<char*>(memory) + gNextOffset);
}

void releaseBlock(void* memory) noexcept {
  blockEntries(memory).reset();
  ::free(memory);
}

// Trivially destructible, so it stays readable while thread-local destructors
// run.
thread_local bool tlLazyConstruction = false;

// Threads that opt in keep the blocks freed on them for their next
// allocations. A cached block still holds its 'entries' shared_ptr and has
// every constructed flag clear. Sanitizer builds never cache, so use-after-free
// of a local stays detectable.
constexpr bool kCacheFreeBlocks = !folly::kIsSanitize;
constexpr size_t kMaxCachedBlocks = 64;

// Trivially destructible, so both stay readable while thread-local destructors
// run.
thread_local size_t tlFreeBlocksLimit = 0;
thread_local bool tlFreeBlocksDestroyed = false;

struct FreeBlocks {
  ~FreeBlocks() {
    tlFreeBlocksDestroyed = true;
    for (size_t i = 0; i < size; ++i) {
      releaseBlock(blocks[i]);
    }
  }

  void* blocks[kMaxCachedBlocks];
  size_t size{0};
};

thread_local FreeBlocks tlFreeBlocks;

void* takeCachedBlock() noexcept {
  // tlFreeBlocksLimit first: threads that never opt in must not construct
  // tlFreeBlocks, which would register a thread-local destructor.
  if (!kCacheFreeBlocks || tlFreeBlocksLimit == 0 || tlFreeBlocksDestroyed ||
      tlFreeBlocks.size == 0) {
    return nullptr;
  }
  return tlFreeBlocks.blocks[--tlFreeBlocks.size];
}

// Lazy threads construct each local on its first use, in FlsRegistry::get().
void constructAll(void* memory) noexcept {
  if (tlLazyConstruction) {
    return;
  }
  for (const auto& entry : *blockEntries(memory)) {
    char* local = static_cast<char*>(memory) + entry.offset;
    entry.constructor(local);
    local[-1] = 1;
  }
}

bool cacheBlock(void* memory) noexcept {
  if (!kCacheFreeBlocks || tlFreeBlocksLimit == 0 || tlFreeBlocksDestroyed ||
      tlFreeBlocks.size >= tlFreeBlocksLimit) {
    return false;
  }
  tlFreeBlocks.blocks[tlFreeBlocks.size++] = memory;
  return true;
}

} // namespace

void FlsRegistry::allocate() {
  if (UNLIKELY(!gFinalized.load(std::memory_order_acquire))) {
    std::lock_guard<std::mutex> lock(gFlsRegistryFinalizeMutex);
    gFinalized.store(true, std::memory_order_release);
  }

  auto& storage = localStorage();
  if (storage != nullptr) {
    return;
  }
  if (void* cached = takeCachedBlock()) {
    constructAll(cached);
    storage = cached;
    return;
  }

  const auto& entries = flsEntries();
  CHECK(entries) << "attempted to allocate local storage after shutdown";

  void* memory;
  // Memory layout:   | locals | FlsEntryListPtr |
  // where every local is preceded by its one-byte constructed flag.
  const size_t total_memory = gNextOffset + sizeof(FlsEntryListPtr);
  auto rv = posix_memalign(&memory, gMaxAlign, total_memory);
  CHECK(rv == 0) << "failed to allocate local storage, return value " << rv;

  // Keep a copy of the 'entries' shared_ptr in the local storage
  new (static_cast<char*>(memory) + gNextOffset) FlsEntryListPtr(entries);
  for (const auto& entry : *entries) {
    static_cast<char*>(memory)[entry.offset - 1] = 0;
  }
  constructAll(memory);
  // Important to set this here since malloc() shims could access
  // local storage
  storage = memory;
}

void FlsRegistry::freeLocalStorage(void* opaque_locals) noexcept {
  if (opaque_locals != nullptr) {
    // Pull the 'entries' shared_ptr from the local storage - this
    // prevents races if the main thread shuts down before other
    // threads complete (since the main thread will clear the
    // shared_ptr in flsEntries()).
    for (const auto& entry : *blockEntries(opaque_locals)) {
      char* local = static_cast<char*>(opaque_locals) + entry.offset;
      if (local[-1] != 0) {
        entry.destructor(local);
        local[-1] = 0;
      }
    }
    if (!cacheBlock(opaque_locals)) {
      releaseBlock(opaque_locals);
    }
  }
}

FlsRegistry::FlsHandle FlsRegistry::registerFls(
    size_t object_size,
    size_t object_align,
    Constructor constructor,
    Destructor destructor) {
  assert(object_size >= object_align);
  assert(constructor != nullptr);
  assert(destructor != nullptr);
  std::lock_guard<std::mutex> lock(gFlsRegistryFinalizeMutex);
  CHECK(!gFinalized.load(std::memory_order_relaxed))
      << "attempt to register a new fiber local after fiber local "
         "storage has been allocated";
  // The byte ahead of each local holds its constructed flag, so the local
  // starts at the first suitably aligned offset past that byte.
  auto offset = gNextOffset + 1;
  if (offset % object_align != 0) {
    offset += object_align - offset % object_align;
  }
  assert(offset % object_align == 0);
  gNextOffset = offset + object_size;
  gMaxAlign = std::max(gMaxAlign, object_align);
  const auto entries = flsEntries();
  CHECK(entries) << "attempted to register a fiber local after shutdown";
  entries->emplace_back(offset, constructor, destructor);
  return offset;
}

void FlsRegistry::setLazyConstruction(bool enable) {
  tlLazyConstruction = enable;
}

void FlsRegistry::setFreedStorageCacheSize(size_t maxBlocks) {
  tlFreeBlocksLimit = std::min(maxBlocks, kMaxCachedBlocks);
}

bool FlsRegistry::isSafe(FlsHandle offset) {
  return offset < gNextOffset;
}

} // namespace facebook::mcrouter::detail
