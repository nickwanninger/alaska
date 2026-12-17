/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2026, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2026, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

#pragma once

#include <alaska/alloc/FreeList.hpp>
#include <alaska/alloc/ThreadOwner.hpp>
#include <errno.h>
#include <stddef.h>

namespace alaska::alloc {

  // The per-thread allocator. It combines a handle policy, which supplies mappings, with an
  // object policy, which supplies object slots. Each policy provides a `Local` type with the
  // per-thread state. A thread cache belongs to one thread at a time. The owner policy binds
  // caches to threads (see ThreadOwner.hpp).
  //
  // Handles must provide:
  //   static bool isLive(void *handle);
  //   Local::tryAcquire, Local::refill, Local::release, Local::releaseStorage.
  //
  // Objects must provide:
  //   static bool fits(size_t), static size_t sizeClass(size_t), static size_t classSize(...),
  //   static size_t usableSize(const void *data), static MappingSlot *mappingOf(void *data);
  //   Local::tryAllocate, Local::refill, Local::tryRelease, Local::releaseSlow,
  //   Local::releaseStorage.
  //
  // A zero `Local` must hold no state, so a zero cache misses every fast path.
  template <class Handles, class Objects, class Owner = Unowned>
  struct ThreadCache {
    using HandlePolicy = Handles;
    using ObjectPolicy = Objects;
    using OwnerPolicy = Owner;

    typename Handles::Local handles;
    typename Objects::Local objects;

    constexpr ThreadCache() = default;
    ThreadCache(const ThreadCache &) = delete;
    ThreadCache &operator=(const ThreadCache &) = delete;


    // True if the object policy can hold an object of `size` bytes.
    static bool fits(size_t size) { return Objects::fits(size); }

    // The usable size of the object behind a live base handle.
    static size_t usableSize(void *handle) {
      return Objects::usableSize(MappingSlot::from(handle)->mapping.get_pointer());
    }


    // Allocate an object of `size` bytes and return its base handle. Call only with a size
    // that fits. Returns null and sets errno to ENOMEM if the system is out of memory.
    ALASKA_INLINE void *alloc(size_t size) {
      size_t cls = Objects::sizeClass(size);

      auto *mapping = handles.tryAcquire();
      if (!mapping) [[unlikely]] {
        return allocSlow(cls, nullptr);
      }

      auto *data = objects.tryAllocate(cls, mapping);
      if (!data) [[unlikely]] {
        return allocSlow(cls, mapping);
      }

      return publish(mapping, data);
    }


    // Allocate an object as `alloc` does and return its address instead of its handle. The
    // object still has a mapping, so the allocator does the same work in both modes.
    ALASKA_INLINE void *allocObject(size_t size) {
      void *handle = alloc(size);
      if (!handle) [[unlikely]] {
        return nullptr;
      }
      return MappingSlot::from(handle)->mapping.get_pointer();
    }


    // Free the object behind a live base handle. Any thread cache can free any handle.
    ALASKA_INLINE void free(void *handle) {
      auto *mapping = MappingSlot::from(handle);
      release(mapping->mapping.get_pointer(), mapping);
    }


    // Free the object at `data`, which allocObject returned. Any thread cache can free it.
    ALASKA_INLINE void freeObject(void *data) { release(data, Objects::mappingOf(data)); }


    // Unmap all storage of this cache. Call only after every object it allocated is free and
    // no other thread can still free one.
    void releaseStorage() {
      objects.releaseStorage();
      handles.releaseStorage();
    }


   private:
    ALASKA_INLINE void release(void *data, MappingSlot *mapping) {
      if (!objects.tryRelease(data)) [[unlikely]] {
        return freeSlow(data, mapping);
      }
      handles.release(mapping);
    }


    // Store the object address in the mapping, invalidate stale HTLB entries for the handle,
    // and return the base handle.
    ALASKA_INLINE static void *publish(MappingSlot *mapping, void *data) {
      mapping->mapping.set_pointer(data);
      return mapping->mapping.to_handle(0);
    }


    // A non-null `mapping` is already taken from the handle policy. A slot miss keeps it. A
    // new thread's first allocation always misses the handle policy, so the owner attaches
    // the cache before the first refill.
    [[gnu::noinline]] void *allocSlow(size_t cls, MappingSlot *mapping) {
      if (!mapping) {
        Owner::attach(*this);
        mapping = handles.refill();
        if (!mapping) {
          errno = ENOMEM;
          return nullptr;
        }

        if (auto *data = objects.tryAllocate(cls, mapping)) {
          return publish(mapping, data);
        }
      }

      auto *data = objects.refill(cls, mapping);
      if (!data) {
        handles.release(mapping);
        errno = ENOMEM;
        return nullptr;
      }
      return publish(mapping, data);
    }


    // The object's page is not the active page of its class. The mapping stays taken until the
    // slot is back in its page.
    [[gnu::noinline]] void freeSlow(void *data, MappingSlot *mapping) {
      objects.releaseSlow(data);
      handles.release(mapping);
    }
  };

}  // namespace alaska::alloc
