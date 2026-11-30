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

#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <sys/types.h>
#include <alaska/config.h>

#include <alaska/util/utils.h>
#include <alaska/util/list_head.h>
#include <alaska/internal/alaska_internal_malloc.h>
#include <alaska/util/PersistentAllocation.h>
#include <alaska/util/Logger.hpp>

#include <ck/utility.h>
#include <ck/template_lib.h> // for ck::move, mostly.
#include <alaska/ftr/ftr.h>



#include <fcntl.h>
#include <unistd.h>
#include <string.h>


#define LTO_INLINE
// #define LTO_INLINE __attribute__((always_inline))


static void show_string(const char *msg) { write(1, msg, strlen(msg)); }




#define alaska_attr_malloc __attribute__((malloc))
#define HANDLE_ADDRSPACE __attribute__((address_space(1)))
#define WORD_ALIGNED(x) (decltype(x))__builtin_assume_aligned(x, sizeof(void *))
// #define WORD_ALIGNED(x) (x)
// check if a pointer is word aligned.
#define IS_WORD_ALIGNED(x) \
  ((((uintptr_t)__builtin_assume_aligned((x), 1)) & (sizeof(void *) - 1)) == 0)
// Fwd decl stuff
namespace alaska {
  class Mapping;
}

extern "C" {
// src/translate.cpp
void *alaska_encode(alaska::Mapping *m, off_t offset);
void *alaska_translate_escape(void *ptr);
void *alaska_translate(void *ptr);
void alaska_release(void *ptr);
void *alaska_ensure_present(alaska::Mapping *m);
}

namespace alaska {

  extern long translation_hits;
  extern long translation_misses;

#if ALASKA_SIZE_BITS < 32
  using handle_id_t = uint64_t;
#else
  using handle_id_t = uint32_t;
#endif



// How many bits of metadata are there.
// The Yukon HTLB reads bits 63:61. Bit 63 set: invalid (fault pending).
// Bit 62: no read. Bit 61: no write. Bits 62 and 61: fault on each access.
// Bits 60:59 are software only. Traced is next to the HTLB bits, so the
// HTLB can read it later.
#define HTE_MD_BITS 5
#define HTE_PTR_BITS (64 - HTE_MD_BITS)
#define HTE_MASK_POINTER ((1UL << HTE_PTR_BITS) - 1)
#define HTE_MASK_PINNED (1UL << 59)
#define HTE_MASK_TRACED (1UL << 60)
#define HTE_MASK_NO_WRITE (1UL << 61)
#define HTE_MASK_NO_READ (1UL << 62)
#define HTE_MASK_PENDING (1UL << 63)

#define ALASKA_SWAP_OFFSET_BITS 46
#define ALASKA_SWAP_SIZE_BITS 12
#define ALASKA_SWAP_TAG_BITS 1
#define ALASKA_SWAP_SIZE_SHIFT ALASKA_SWAP_OFFSET_BITS
#define ALASKA_SWAP_TAG_SHIFT (ALASKA_SWAP_OFFSET_BITS + ALASKA_SWAP_SIZE_BITS)
#define ALASKA_SWAP_OFFSET_MASK ((1UL << ALASKA_SWAP_OFFSET_BITS) - 1)
#define ALASKA_SWAP_SIZE_MASK (((1UL << ALASKA_SWAP_SIZE_BITS) - 1) << ALASKA_SWAP_SIZE_SHIFT)
#define ALASKA_SWAP_TAG_MASK (1UL << ALASKA_SWAP_TAG_SHIFT)

static_assert(ALASKA_SWAP_OFFSET_BITS + ALASKA_SWAP_SIZE_BITS + ALASKA_SWAP_TAG_BITS ==
                  HTE_PTR_BITS,
              "swap encoding must fit in the Mapping payload bits");

#define HTE_IS_PENDING(value) (((value)&HTE_MASK_PENDING) != 0)
#define HTE_IS_TRACED(value) (((value)&HTE_MASK_TRACED) != 0)
#define HTE_IS_PINNED(value) (((value)&HTE_MASK_PINNED) != 0)
#define HTE_GET_POINTER(value) ((void *)((value)&HTE_MASK_POINTER))

#define HTE_SET_MASK(value, mask, to) \
  do {                                \
    if (to) {                         \
      (value) |= (mask);              \
    } else {                          \
      (value) &= ~(mask);             \
    }                                 \
  } while (0)


  class Mapping {
   private:
    union {
      // struct {
      //   uint64_t _value : 61;
      //   uint64_t pinned : 1;
      //   uint64_t access_trace : 1;
      //   uint64_t pending_fault : 1;
      // };
      uint64_t value;
    };


   public:
    ALASKA_INLINE void *get_pointer(void) const {
      return (void *)((uint64_t)this->value & HTE_MASK_POINTER);
    }
    ALASKA_INLINE void *get_pointer_fast(void) const { return get_pointer(); }
    ALASKA_INLINE uint64_t payload_bits(void) const { return this->value & HTE_MASK_POINTER; }

    inline void invalidate(void) {
#if defined(__riscv) && !defined(ALASKA_YUKON_NO_HARDWARE)
#if ALASKA_YUKON_INVAL == 0
      // Fence *before* the handle invalidation.
      // __asm__ volatile("fence" ::: "memory");
      __asm__ volatile("csrw 0xc4, %0" ::"rK"((uint64_t)handle_id()) : "memory");
#elif ALASKA_YUKON_INVAL == 1 || ALASKA_YUKON_INVAL == 2
      // A store to HTLB control register 1 (INVALIDATE) of the handle: top
      // bits 11, the HID, then the register number times 8. The HTLB runs it
      // after the store commits and all older stores are done. The fence
      // keeps younger accesses from using the old entry.
      uint64_t ctrl = (3UL << 62) | ((uint64_t)handle_id() << 32) | (1 * 8);
      __asm__ volatile("" ::: "memory");  // emit the HTE store first
      *(volatile uint64_t *)ctrl = 0;
#if ALASKA_YUKON_INVAL == 1
      __asm__ volatile("fence rw, rw" ::: "memory");
#endif
#elif ALASKA_YUKON_INVAL != 3
#error "ALASKA_YUKON_INVAL must be 0, 1, 2 or 3"
#endif
#endif
    }

    void set_pointer(void *ptr) {
      // reset();

      this->value = (uint64_t)ptr;
      invalidate();
    }



    // Get the next mapping in the free list. Returns NULL
    // if this isn't a free handle
    alaska::Mapping *get_next(void) {
      if (is_free()) return NULL;
      return (alaska::Mapping *)this->value;
    }

    bool is_free(void) const { return is_free_value(this->value); }

    // Is `v` the value of a free mapping (this mapping)?
    bool is_free_value(uint64_t v) const {
      // A mapping is free if the pointer is NULL, or if the pointer points to a location within the
      // same 2mb page as the mapping itself.

      if (v == 0) return true;

      // Check if the pointer is within the same 2mb page as the mapping itself
      uintptr_t mapping_addr = (uintptr_t)this;
      uintptr_t ptr_addr = (uintptr_t)v;
      uintptr_t mapping_page = mapping_addr & ~(0x1fffff);  // 2MB page size
      uintptr_t ptr_page = ptr_addr & ~(0x1fffff);          // 2MB page size
      if (mapping_page == ptr_page) {
        // The pointer is within the same 2mb page as the mapping itself
        return true;
      }
      // TODO:
      return false;
    }

    // Atomically set the bits `set` and clear the bits `clear` of a mapping that holds an
    // object in memory. A free or swapped out mapping does not change. Another thread can
    // allocate or free this mapping at the same time: a free writes the free list link, and
    // then the compare and swap fails. Returns true if the value changed, and then the old
    // value in `old`.
    bool try_update_bits(uint64_t set, uint64_t clear, uint64_t *old = nullptr) {
      uint64_t v = __atomic_load_n(&this->value, __ATOMIC_RELAXED);
      while (true) {
        if (is_free_value(v)) return false;
        if ((v & HTE_MASK_PENDING) && (v & ALASKA_SWAP_TAG_MASK)) return false;  // swapped out
        uint64_t n = (v | set) & ~clear;
        if (n == v) return false;
        if (__atomic_compare_exchange_n(
                &this->value, &v, n, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
          if (old) *old = v;
          return true;
        }
      }
    }

    // Set or clear the invalid bit (see try_update_bits). Returns true if the bit changed,
    // and then the object pointer in `ptr`.
    bool try_set_invalid(bool to, void **ptr = nullptr) {
      uint64_t old;
      if (!try_update_bits(to ? HTE_MASK_PENDING : 0, to ? 0 : HTE_MASK_PENDING, &old)) return false;
      if (ptr) *ptr = HTE_GET_POINTER(old);
      return true;
    }


    bool is_pinned(void) const { return HTE_IS_PINNED(value); }
    void set_pinned(bool to) { HTE_SET_MASK(this->value, HTE_MASK_PINNED, to); }
    bool fault_pending(void) const { return HTE_IS_PENDING(value); }
    void set_fault_pending(bool to) { HTE_SET_MASK(this->value, HTE_MASK_PENDING, to); }
    bool access_traced(void) const { return HTE_IS_TRACED(value); }
    void set_access_traced(bool to) { HTE_SET_MASK(value, HTE_MASK_TRACED, to); }

    bool is_swapped_out(void) const {
      return fault_pending() && ((payload_bits() & ALASKA_SWAP_TAG_MASK) != 0);
    }

    uint64_t swap_offset(void) const { return payload_bits() & ALASKA_SWAP_OFFSET_MASK; }

    uint16_t swapped_object_size(void) const {
      return (payload_bits() & ALASKA_SWAP_SIZE_MASK) >> ALASKA_SWAP_SIZE_SHIFT;
    }

    void set_swapped(uint64_t byte_offset, size_t object_size) {
      if (byte_offset > ALASKA_SWAP_OFFSET_MASK) abort();
      if (object_size >= (1UL << ALASKA_SWAP_SIZE_BITS)) abort();

      uint64_t metadata = value & ~HTE_MASK_POINTER;
      uint64_t payload = ALASKA_SWAP_TAG_MASK | (byte_offset & ALASKA_SWAP_OFFSET_MASK) |
                         ((uint64_t)object_size << ALASKA_SWAP_SIZE_SHIFT);
      this->value = metadata | payload;
      set_fault_pending(true);
      invalidate();
    }

    uint64_t get_raw_value(void) const { return value; }


    // Fault if any of bits 63:60 is set. Software translation does not know
    // if the access is a read or a write, so no read and no write fault on
    // each access. One shift and a branch, with no mask constant.
    bool should_software_fault(void) const {
      static_assert(HTE_MASK_TRACED == (1UL << 60), "traced must be the lowest fault bit");
      return (value >> 60) != 0;
    }

    void reset(void) {
      this->value = 0;
      invalidate();
    }


    // Encode a handle into the representation used in the
    // top-half of a handle encoding
    ALASKA_INLINE uint64_t encode(void) const {
      auto out = (uint64_t)((uint64_t)this >> ALASKA_SQUEEZE_BITS);
      return out;
      return false;
    }

    ALASKA_INLINE handle_id_t handle_id(void) const {
      uint64_t out = ((uint64_t)encode() << ALASKA_SIZE_BITS);
      return (out & ~(1UL << 63)) >> ALASKA_SIZE_BITS;
    }


    // Encode a mapping into a handle that can be later translated by
    // compiler-inserted means.
    ALASKA_INLINE void *to_handle(uint32_t offset = 0) const {
      // The table ensures the m address has bit 32 set. This meaning
      // decoding just checks is a 'is the top bit set?'
      uint64_t out = ((uint64_t)encode() << ALASKA_SIZE_BITS) + offset;
      // printf("encode %p %zu -> %p\n", this, offset, out);
      return (void *)out;
    }

    static void *translate(void *handle) {
      auto h = alaska::Mapping::from_handle_safe(handle);
      if (h == nullptr) return handle;
      return h->get_pointer();
    }

    // Extract an encoded mapping out of the bits of a handle. WARNING: this function does not
    // perform any checking, and will blindly translate any pointer regardless of if it really
    // contains a handle internally.
    static ALASKA_INLINE alaska::Mapping *from_handle(void *handle) {
      return WORD_ALIGNED(
          (alaska::Mapping *)(((uint64_t)handle) >> (ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS)));
    }

    static ALASKA_INLINE uint64_t offset_from_handle(void *handle) {
      return (uint64_t)handle & ((1UL << ALASKA_SIZE_BITS) - 1);
    }

    static ALASKA_INLINE bool is_handle_slow(void *ptr) { return ((uint64_t)ptr >> 62) == 0b10; }
    // Extract an encoded mapping out of the bits of a handle. This variant of the function
    // will first check if the pointer provided is a handle. If it is not, this method will
    // return null.
    static ALASKA_INLINE alaska::Mapping *from_handle_safe(void *ptr) {
      if (alaska::Mapping::is_handle_slow(ptr)) {
        return (alaska::Mapping *)((uint64_t)ptr >> (ALASKA_SIZE_BITS - ALASKA_SQUEEZE_BITS));
      }
      // Return null if the pointer is not really a handle
      return nullptr;
    }

    static void *handle_from_hid(handle_id_t id) {
      uint64_t handle = (1UL << 63) | ((uint64_t)id << ALASKA_SIZE_BITS);
      return (void *)handle;
    }

    static ALASKA_INLINE alaska::Mapping *from_handle_id(handle_id_t id) {
      uint64_t handle = (1UL << 63) | ((uint64_t)id << ALASKA_SIZE_BITS);
      return from_handle((void *)handle);
    }

    // Check if a pointer is a handle or not (is the top bit is set?)
    static ALASKA_INLINE bool is_handle(void *ptr) {
      return (int64_t)ptr < 0;  // This is quicker than shifting and masking :)
    }
  };

  static_assert(sizeof(alaska::Mapping) == 8,
                "Mapping must be 8 bytes to fit in a handle. Please fix this.");

  // runtime.cpp
  extern void record_translation_info(bool hit);



  inline void handle_memcpy(void *dst, void *src, size_t size) {
    void *src_data = alaska::Mapping::translate(src);
    void *dst_data = alaska::Mapping::translate(dst);
    memcpy(dst_data, src_data, size);
  }

  inline void handle_memset(void *dst, int value, size_t size) {
    void *dst_data = alaska::Mapping::translate(dst);
    memset(dst_data, value, size);
  }



  // Construct an array of length `length` with default constructors
  template <typename T>
  T *make_object_array(size_t length) {
    // Allocate raw memory for the object
    auto ptr = (T *)alaska_internal_calloc(length, sizeof(T));

    for (size_t i = 0; i < length; i++) {
      // Use placement new to construct the object in the allocated memory
      ::new (ptr + i) T();
    }
    return ptr;
  }
  // Construct an array of length `length` with default constructors
  template <typename T>
  void delete_object_array(T *array, size_t length) {
    for (size_t i = 0; i < length; i++) {
      // call dtor
      array[i].~T();
    }
    alaska_internal_free((void *)array);
  }



  class InternalHeapAllocated {
   public:
    void *operator new(size_t size) { return alaska_internal_malloc(size); }
    void operator delete(void *ptr) { alaska_internal_free(ptr); }
  };

}  // namespace alaska
