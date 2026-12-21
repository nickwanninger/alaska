/*
 * This file is part of the Alaska Handle-Based Memory Management System
 *
 * Copyright (c) 2023, Nick Wanninger <ncw@u.northwestern.edu>
 * Copyright (c) 2023, The Constellation Project
 * All rights reserved.
 *
 * This is free software.  You are permitted to use, redistribute,
 * and modify it as specified in the file "LICENSE".
 */

// libyukon replaces malloc and returns handles. The Yukon HTLB translates them in hardware, so
// the program needs no compiler transformation.

#include <rt/Allocator.hpp>

// glibc allocated any pointer that this library did not, so foreign pointers go to __libc_free.
using YukonAllocator =
    alaska::alloc::Allocator<alaska::RuntimeCache,
                             alaska::alloc::LargeHeap<alaska::alloc::LibcForeign>>;

#if defined(__riscv) && !defined(ALASKA_YUKON_NO_HARDWARE)
#define YUKON_HFAULT 1
#include "./hfault.h"
#endif

#include "./shared.h"
