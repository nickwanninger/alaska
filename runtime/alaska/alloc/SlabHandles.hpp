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
#include <alaska/alloc/Region.hpp>

namespace alaska::alloc {

  // A handle slab. The descriptor occupies the first entries of the slab, so no handle has an
  // ID in that range.
  struct Slab : FreeList<MappingSlot> {
    Slab *nextOwned;

    static Slab *of(const MappingSlot *slot) { return regionOf<Slab, slabBytes>(slot); }

    bool supply() { return FreeList::supply(uintptr_t(this) + slabBytes, sizeof(MappingSlot)); }
  };


  // A handle policy. Each thread cache owns a list of slabs and takes mappings from one active
  // slab. A free into the active slab is local on the fast path. A free into any other slab of
  // the same cache is local on the slow path. A free into a slab of another cache goes to that
  // slab's remote list, which the owner drains when it refills from the slab.
  struct SlabHandles {
    // True if `handle` names a live mapping in a reserved slab. The handle may carry an offset.
    static bool isLive(void *handle) {
      auto *mapping = alaska::Mapping::from_handle_safe(handle);
      if (!mapping) {
        return false;
      }

      // Offset bits above the squeeze shift land in the low bits of the mapping address.
      uintptr_t address = uintptr_t(mapping) & ~(sizeof(MappingSlot) - 1);
      if (!isReservedSlab(address) || address % slabBytes < sizeof(Slab)) {
        return false;
      }
      return !reinterpret_cast<alaska::Mapping *>(address)->is_free();
    }


    // The per-thread state. Only the owning thread calls these methods.
    struct Local {
      Slab *active{};
      Slab *owned{};
      // Zero until the first slab reservation.
      uint64_t owner{};

      // Pop a mapping from the active slab. Returns null if the active slab is empty.
      ALASKA_INLINE MappingSlot *tryAcquire() { return active ? active->take() : nullptr; }

      // Make a slab with free mappings active and pop one. Returns null if no slab can be
      // reserved.
      [[gnu::noinline]] MappingSlot *refill() {
        if (active && active->supply()) {
          return active->take();
        }

        for (auto *slab = owned; slab; slab = slab->nextOwned) {
          if (slab != active && slab->supply()) {
            active = slab;
            return active->take();
          }
        }

        void *memory = reserveSlab();
        if (!memory) {
          return nullptr;
        }
        if (!owner) {
          owner = newOwnerToken();
        }
        active = static_cast<Slab *>(memory);
        active->owner = owner;
        active->cursor = uintptr_t(active) + sizeof(Slab);
        active->nextOwned = owned;
        owned = active;
        active->supply();
        return active->take();
      }

      // Return a mapping that this cache or another cache took.
      ALASKA_INLINE void release(MappingSlot *slot) {
        auto *slab = Slab::of(slot);
        if (slab == active) [[likely]] {
          slab->put(slot);
          return;
        }
        releaseSlow(slab, slot);
      }

      // Return a mapping into a slab that is not active.
      [[gnu::noinline]] void releaseSlow(Slab *slab, MappingSlot *slot) {
        // Only the owner touches `available`, so a free into its own slab needs no atomic.
        if (slab->ownedBy(owner)) {
          slab->put(slot);
          return;
        }
        slab->pushRemote(slot);
      }

      // Unmap every owned slab. Call only after every mapping in them is free and no other
      // thread can still return one.
      void releaseStorage() {
        while (owned) {
          auto *next = owned->nextOwned;
          releaseSlab(owned);
          owned = next;
        }
        active = nullptr;
      }
    };
  };

}  // namespace alaska::alloc
