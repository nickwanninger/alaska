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
#include <stddef.h>

namespace alaska::alloc {

  // The per-thread allocator. It combines a handle policy, which supplies mappings, with an
  // object policy, which supplies object slots. Each policy provides a `Local` type with the
  // per-thread state. A thread cache belongs to one thread at a time.
  //
  // Handles must provide:
  //   static bool isLive(void *handle);
  //   Local::tryAcquire, Local::refill, Local::release, Local::releaseStorage.
  //
  // Objects must provide:
  //   static bool fits(size_t), static uint32_t sizeClass(size_t), static size_t classSize(...),
  //   static size_t usableSize(const void *data);
  //   Local::tryAllocate, Local::refill, Local::tryRelease, Local::releaseRemote,
  //   Local::releaseStorage.
  template <class Handles, class Objects>
  struct ThreadCache {
    using HandlePolicy = Handles;
    using ObjectPolicy = Objects;

    typename Handles::Local handles;
    typename Objects::Local objects;

    ThreadCache() = default;
    ThreadCache(const ThreadCache &) = delete;
    ThreadCache &operator=(const ThreadCache &) = delete;


    // True if the object policy can hold an object of `size` bytes.
    static bool fits(size_t size) { return Objects::fits(size); }

    // The usable size of the object behind a live base handle.
    static size_t usableSize(void *handle) {
      return Objects::usableSize(MappingSlot::from(handle)->mapping.get_pointer());
    }


    // Allocate an object of `size` bytes and return its base handle. Call only with a size
    // that fits. Returns null if the system is out of memory.
    void *alloc(size_t size) {
      uint32_t cls = Objects::sizeClass(size);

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


    // Free the object behind a live base handle. Any thread cache can free any handle.
    void free(void *handle) {
      auto *mapping = MappingSlot::from(handle);
      void *data = mapping->mapping.get_pointer();

      if (!objects.tryRelease(data)) [[unlikely]] {
        Objects::Local::releaseRemote(data);
      }
      handles.release(mapping);
    }


    // Unmap all storage of this cache. Call only after every object it allocated is free and
    // no other thread can still free one.
    void releaseStorage() {
      objects.releaseStorage();
      handles.releaseStorage();
    }


   private:
    // Store the object address in the mapping, invalidate stale HTLB entries for the handle,
    // and return the base handle.
    static void *publish(MappingSlot *mapping, void *data) {
      mapping->mapping.set_pointer(data);
      return mapping->mapping.to_handle(0);
    }


    // A non-null `mapping` is already taken from the handle policy. A slot miss keeps it.
    [[gnu::noinline]] void *allocSlow(uint32_t cls, MappingSlot *mapping) {
      if (!mapping) {
        mapping = handles.refill();
        if (!mapping) {
          return nullptr;
        }

        if (auto *data = objects.tryAllocate(cls, mapping)) {
          return publish(mapping, data);
        }
      }

      auto *data = objects.refill(cls, mapping);
      if (!data) {
        handles.release(mapping);
        return nullptr;
      }
      return publish(mapping, data);
    }
  };

}  // namespace alaska::alloc
