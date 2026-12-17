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
#include <errno.h>
#include <string.h>

namespace alaska::alloc {

  // The allocation interface of a runtime. A request that `Cache` can hold gets a handle from
  // the calling thread's cache, which the cache's owner policy provides. Any other request goes
  // to `Large`, which returns raw pointers. Every function also accepts a raw pointer from
  // `Large` or from code that Alaska did not compile.
  template <class Cache, class Large>
  struct Allocator {
    // The calling thread's cache.
    ALASKA_INLINE static Cache &local() { return Cache::OwnerPolicy::template local<Cache>(); }

    // True if `pointer` is a live handle from this allocator. The handle may carry an offset.
    static bool isLiveHandle(void *pointer) { return Cache::HandlePolicy::isLive(pointer); }


    // Returns null and sets errno to ENOMEM if the system is out of memory.
    ALASKA_INLINE static void *halloc(size_t size) {
      if (!Cache::fits(size)) [[unlikely]] {
        return Large::alloc(size);
      }

      return local().alloc(size);
    }


    static void *hcalloc(size_t count, size_t size) {
      size_t bytes;
      if (__builtin_mul_overflow(count, size, &bytes)) {
        errno = ENOMEM;
        return nullptr;
      }

      if (!Cache::fits(bytes)) {
        return Large::calloc(count, size);
      }

      void *handle = halloc(bytes);
      if (handle) {
        memset(alaska::Mapping::translate(handle), 0, bytes);
      }
      return handle;
    }


    // A handle that keeps its size class comes back unchanged. Any other resize allocates,
    // copies and frees, so the result is a new handle or pointer.
    static void *hrealloc(void *pointer, size_t size) {
      if (!pointer) {
        return halloc(size);
      }
      if (size == 0) {
        hfree(pointer);
        return nullptr;
      }

      bool isHandle = alaska::Mapping::is_handle_slow(pointer);
      if (!isHandle && !Cache::fits(size)) {
        return Large::realloc(pointer, size);
      }

      using Objects = typename Cache::ObjectPolicy;
      size_t oldSize = usableSize(pointer);
      if (isHandle && Cache::fits(size) &&
          Objects::sizeClass(size) == Objects::sizeClass(oldSize)) {
        return pointer;
      }

      void *result = halloc(size);
      if (!result) {
        return nullptr;
      }
      memcpy(alaska::Mapping::translate(result), alaska::Mapping::translate(pointer),
             oldSize < size ? oldSize : size);
      hfree(pointer);
      return result;
    }


    ALASKA_INLINE static void hfree(void *pointer) {
      if (!alaska::Mapping::is_handle_slow(pointer)) [[unlikely]] {
        return Large::free(pointer);
      }

      local().free(pointer);
    }


    ALASKA_INLINE static size_t usableSize(void *pointer) {
      if (!alaska::Mapping::is_handle_slow(pointer)) {
        return Large::usableSize(pointer);
      }
      return Cache::usableSize(pointer);
    }
  };

}  // namespace alaska::alloc
