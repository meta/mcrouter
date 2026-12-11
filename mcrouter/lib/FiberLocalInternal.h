/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <cassert>
#include <cstdint>

#include <folly/Likely.h>
#include <folly/SingletonThreadLocal.h>
#include <folly/fibers/FiberManager.h>

namespace facebook::mcrouter::detail {

/**
 * Registry for thread/fiber local variables.
 */
class FlsRegistry {
 public:
  using FlsHandle = std::size_t;
  using Constructor = void (*)(void* location);
  using Destructor = void (*)(void* location);

  /**
   * @return pointer to the local at the given offset. On threads that opted
   *   into lazy construction it is constructed here, with `constructor`, on
   *   its first use in the thread or fiber; on other threads allocate()
   *   already constructed every local.
   */
  static void* get(FlsHandle offset, Constructor constructor) noexcept {
    auto& storage = localStorage();
    if (UNLIKELY(storage == nullptr)) {
      allocate();
    }
    assert(isSafe(offset));
    char* local = static_cast<char*>(storage) + offset;
    // Each local is preceded by its constructed flag; see registerFls().
    char& constructed = local[-1];
    if (UNLIKELY(!constructed)) {
      constructor(local);
      constructed = 1;
    }
    return local;
  }

  /**
   * Free a set of local variables, destroying each constructed one.
   */
  static void freeLocalStorage(void* opaque_locals) noexcept;

  /**
   * Allocate storage for all local variables of this thread or fiber and,
   * unless the calling thread opted into lazy construction, construct them.
   * Does nothing if this thread's or fiber's locals are already allocated.
   */
  static void allocate();

  /**
   * Construct the locals of storage allocated on the calling thread from now
   * on as each is first used, instead of all of them at allocation. Pays off
   * on threads whose fibers touch few of the registered locals.
   */
  static void setLazyConstruction(bool enable);

  /**
   * Keep up to `maxBlocks` storage blocks freed on the calling thread for its
   * next allocations instead of freeing them. 0, the default, frees every
   * block.
   */
  static void setFreedStorageCacheSize(std::size_t maxBlocks);

  /**
   * Register a new fiber local.
   *
   * @param object_size Size of the object type to register.
   * @param object_align Alignment of the object type to register.
   * @param constructor Function to initialize the variable.
   * @param destructor Function to deinitialize the variable.
   * @return handle for the new fiber local.
   */
  static FlsHandle registerFls(
      std::size_t object_size,
      std::size_t object_align,
      Constructor constructor,
      Destructor destructor);

 private:
  FlsRegistry(); // not constructible

  /**
   * @return true if the given offset into localStorage is safe
   */
  static bool isSafe(FlsHandle offset);

  static void*& localStorage();
};

struct FlsWrapper {
  // Fibers library will inherit the local data from parent fiber, we
  // don't want this.
  FlsWrapper() : ptr(nullptr) {}
  FlsWrapper(const FlsWrapper& /*cpy*/) : ptr(nullptr) {}
  FlsWrapper& operator=(const FlsWrapper& other) = delete;

  ~FlsWrapper() {
    void* tmp_ptr = ptr;
    // We need to clear the ptr to prevent use-after-free during
    // exit. Due to undefined global destruction order across
    // translation units, we could end up calling the destructor on
    // the thread local FlsWrapper, while destroying another type
    // later on the same thread might try to access this ptr
    ptr = nullptr;
    FlsRegistry::freeLocalStorage(tmp_ptr);
  }

  void* ptr;
};

} // namespace facebook::mcrouter::detail

namespace folly::fibers {

// EventBase teardown can access fiber locals from a pthread TLS destructor,
// after ordinary C++ thread locals have already been destroyed.
template <>
inline facebook::mcrouter::detail::FlsWrapper&
FiberManager::localThread<facebook::mcrouter::detail::FlsWrapper>() {
  return SingletonThreadLocal<facebook::mcrouter::detail::FlsWrapper>::get();
}

} // namespace folly::fibers

namespace facebook::mcrouter::detail {

inline void*& FlsRegistry::localStorage() {
  return folly::fibers::local<detail::FlsWrapper>().ptr;
}

} // namespace facebook::mcrouter::detail
