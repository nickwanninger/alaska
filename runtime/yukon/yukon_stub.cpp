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

// libyukon_stub replaces malloc with the same allocator as libyukon, but returns object
// addresses instead of handles. The allocator does the same work, including the mapping and
// its HTLB invalidation, so a comparison with libyukon isolates handle translation.

#include <rt/Allocator.hpp>

using YukonAllocator =
    alaska::alloc::Allocator<alaska::RuntimeCache,
                             alaska::alloc::LargeHeap<alaska::alloc::LibcForeign>,
                             alaska::alloc::PointerMode>;

#include "./shared.h"
