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

#include <alaska/alloc/Allocator.hpp>
#include <alaska/vm/Vm.hpp>

namespace alaska::vm {

  // HandleMode with the Svalbard VM hooks (see Vm.hpp). The program gets handles. An
  // allocation first makes space under the budget. A free, a realloc and a size query of an
  // out object do not swap it in, except realloc, which must copy its bytes.
  template <class Cache>
  struct VmHandleMode {
    using Objects = typename Cache::ObjectPolicy;
    using Base = alloc::HandleMode<Cache>;

    ALASKA_INLINE static bool isCached(void *pointer) { return Base::isCached(pointer); }

    ALASKA_INLINE static void *alloc(Cache &cache, size_t size) {
      if (vm::active) {
        vm::reserve(Objects::classSize(Objects::sizeClass(size)));
      }
      return cache.alloc(size);
    }

    ALASKA_INLINE static void free(Cache &cache, void *pointer) {
      if (vm::active && vm::release(pointer)) {
        return;
      }
      cache.free(pointer);
    }

    static void *dataOf(void *pointer) {
      if (vm::active) {
        return vm::resident(pointer);
      }
      return Base::dataOf(pointer);
    }

    static size_t usableSize(void *pointer) {
      if (vm::active) {
        if (size_t size = vm::outSize(pointer)) {
          return size;
        }
      }
      return Base::usableSize(pointer);
    }
  };

}  // namespace alaska::vm
