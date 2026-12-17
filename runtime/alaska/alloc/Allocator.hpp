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

#include <alaska/alaska.hpp>
#include <alaska/alloc/Region.hpp>
#include <errno.h>
#include <string.h>

namespace alaska::alloc {

  // The program gets handles for objects that the thread cache holds.
  template <class Cache>
  struct HandleMode {
    ALASKA_INLINE static bool isCached(void *pointer) {
      return alaska::Mapping::is_handle_slow(pointer);
    }

    ALASKA_INLINE static void *alloc(Cache &cache, size_t size) { return cache.alloc(size); }

    ALASKA_INLINE static void free(Cache &cache, void *pointer) { cache.free(pointer); }

    static void *dataOf(void *pointer) { return alaska::Mapping::translate(pointer); }

    static size_t usableSize(void *pointer) { return Cache::usableSize(pointer); }
  };


  // The program gets object addresses, and the allocator does the same work as in HandleMode.
  // This is the stub that measures the allocator without handle translation.
  template <class Cache>
  struct PointerMode {
    using Objects = typename Cache::ObjectPolicy;

    ALASKA_INLINE static bool isCached(void *pointer) {
      return isPageAddress(reinterpret_cast<uintptr_t>(pointer));
    }

    ALASKA_INLINE static void *alloc(Cache &cache, size_t size) { return cache.allocObject(size); }

    ALASKA_INLINE static void free(Cache &cache, void *pointer) { cache.freeObject(pointer); }

    static void *dataOf(void *pointer) { return pointer; }

    static size_t usableSize(void *pointer) { return Objects::usableSize(pointer); }
  };


  // The allocation interface of a runtime. A request that `Cache` can hold goes to the calling
  // thread's cache, which the cache's owner policy provides; `Mode` decides whether the program
  // gets the handle or the object address. Any other request goes to `Large`, which returns raw
  // pointers. Every function also accepts a raw pointer from `Large` or a foreign pointer, which
  // `Large` passes to its foreign policy.
  template <class Cache, class Large, template <class> class Mode = HandleMode>
  struct Allocator {
    using Objects = typename Cache::ObjectPolicy;
    using Access = Mode<Cache>;

    // The calling thread's cache.
    ALASKA_INLINE static Cache &local() { return Cache::OwnerPolicy::template local<Cache>(); }

    // True if `pointer` is a live handle from this allocator. The handle may carry an offset.
    static bool isLiveHandle(void *pointer) { return Cache::HandlePolicy::isLive(pointer); }


    // Returns null and sets errno to ENOMEM if the system is out of memory.
    ALASKA_INLINE static void *halloc(size_t size) {
      if (!Cache::fits(size)) [[unlikely]] {
        return hallocUncached(size);
      }
      return Access::alloc(local(), size);
    }


    // `alignment` must be a power of two. The cache aligns every object to 16 bytes.
    static void *hallocAligned(size_t alignment, size_t size) {
      if (alignment <= 16) {
        return halloc(size);
      }
      return Large::allocAligned(alignment, size);
    }


    static void *hcalloc(size_t count, size_t size) {
      size_t bytes;
      if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return nullptr;
      }

      if (bytes != 0 && !Cache::fits(bytes)) {
        return Large::calloc(bytes);
      }

      void *pointer = halloc(bytes);
      if (pointer) {
        memset(Access::dataOf(pointer), 0, bytes);
      }
      return pointer;
    }


    // An object of the cache that keeps its size class comes back unchanged, and so does a
    // large object that still fits its run. Any other resize allocates, copies and frees.
    static void *hrealloc(void *pointer, size_t size) {
      if (!pointer) {
        return halloc(size);
      }
      if (size == 0) {
        hfree(pointer);
        return nullptr;
      }

      bool cached = Access::isCached(pointer);
      if (!cached && !Cache::fits(size) && !Large::owns(pointer)) {
        return Large::reallocForeign(pointer, size);
      }

      size_t oldSize = usableSize(pointer);
      if (cached && Cache::fits(size) && Objects::sizeClass(size) == Objects::sizeClass(oldSize)) {
        return pointer;
      }
      if (!cached && !Cache::fits(size) && size <= oldSize) {
        return pointer;
      }

      void *result = halloc(size);
      if (!result) {
        return nullptr;
      }
      void *from = cached ? Access::dataOf(pointer) : pointer;
      void *to = Cache::fits(size) ? Access::dataOf(result) : result;
      memcpy(to, from, oldSize < size ? oldSize : size);
      hfree(pointer);
      return result;
    }


    ALASKA_INLINE static void hfree(void *pointer) {
      if (!Access::isCached(pointer)) [[unlikely]] {
        return Large::free(pointer);
      }
      Access::free(local(), pointer);
    }


    ALASKA_INLINE static size_t usableSize(void *pointer) {
      if (!Access::isCached(pointer)) {
        return Large::usableSize(pointer);
      }
      return Access::usableSize(pointer);
    }


   private:
    // Size 0 gets the smallest object of the cache, so each call returns a distinct pointer.
    [[gnu::noinline]] static void *hallocUncached(size_t size) {
      if (size == 0) {
        return Access::alloc(local(), 1);
      }
      return Large::alloc(size);
    }
  };

}  // namespace alaska::alloc
