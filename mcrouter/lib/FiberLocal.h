/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * This source code is licensed under the MIT license found in the
 * LICENSE file in the root directory of this source tree.
 */

#pragma once

#include <mcrouter/lib/FiberLocalInternal.h>

namespace facebook::mcrouter {

/**
 * Like thread_local, but fiber compatible.  In a fiber context, every
 * active fiber has a distinct variable instance per (T, Tag) tuple.
 * Outside of a fiber, this behaves like a regular thread_local.
 *
 * T must be no-throw constructible.
 */
template <typename T, typename Tag>
class FiberLocal {
 public:
  static_assert(
      std::is_nothrow_constructible<T>::value,
      "T must be nothrow constructible");

  /**
   * @return R/W reference to this thread's or fiber's local instance.
   */
  static T& ref() {
    return *static_cast<T*>(
        detail::FlsRegistry::get(handle_, &FiberLocal<T, Tag>::construct));
  }

 private:
  FiberLocal() = delete; // not constructible

  static detail::FlsRegistry::FlsHandle handle_;

  static void construct(void* location) noexcept {
    assert(location != nullptr);
    assert(reinterpret_cast<uintptr_t>(location) % alignof(T) == 0);
    new (location) T();
  }

  static void destruct(void* location) noexcept {
    static_cast<T*>(location)->~T();
  }
};

template <typename T, typename Tag>
detail::FlsRegistry::FlsHandle FiberLocal<T, Tag>::handle_ =
    detail::FlsRegistry::registerFls(
        sizeof(T),
        alignof(T),
        &FiberLocal<T, Tag>::construct,
        &FiberLocal<T, Tag>::destruct);

/**
 * Makes fibers started on the calling thread from now on, and the thread
 * itself if it has not used a fiber local yet, construct each fiber local
 * on its first use instead of all registered ones up front. Off by default.
 */
inline void constructFiberLocalsOnFirstUse(bool enable) {
  detail::FlsRegistry::setLazyConstruction(enable);
}

/**
 * Keeps up to `maxBlocks` fiber-local storage blocks freed on the calling
 * thread for reuse by its next fibers instead of freeing them, saving an
 * allocation per fiber on threads that run a short fiber per request. 0, the
 * default, frees every block.
 */
inline void cacheFreedFiberLocalStorage(std::size_t maxBlocks) {
  detail::FlsRegistry::setFreedStorageCacheSize(maxBlocks);
}

/**
 * Pass FiberLocalType() to the FiberManager constructor
 */
using FiberLocalType = folly::fibers::LocalType<detail::FlsWrapper>;

} // namespace facebook::mcrouter
