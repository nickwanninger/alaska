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

#ifndef LZ4_STATIC_LINKING_ONLY
#define LZ4_STATIC_LINKING_ONLY
#endif
#include <alaska/compression/lz4.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>

namespace alaska::vm {

  // LZ4 with a dictionary that all records share. A record is a few hundred bytes, too little for
  // LZ4 to find much repetition inside it, but records resemble each other.
  //
  // The dictionary comes from the program's own objects. collect() copies some of the first records.
  // When there are enough, it cuts several candidates out of them, packs the same test records with
  // each one, and keeps the best. The choice runs once, and the dictionary then stays the same:
  // records that are packed with it need it to unpack. A program whose data changes later keeps a
  // dictionary that fits less well.
  //
  // The caller holds the VM lock for every method.
  class StoreDictionary {
   public:
    static constexpr size_t bytes = 4096;


    // Forget the dictionary, and make the next one from `sampleSize` bytes of records. No record
    // that was packed with the old one can be left.
    void reset(size_t sampleSize) {
      dropSample();
      sampleBytes = sampleSize < minSample ? minSample : sampleSize;
      ready = false;
      seen = 0;
    }


    bool isReady() const { return ready; }


    // Look at the raw bytes of a record that leaves, until the dictionary is ready.
    void collect(const char *raw, size_t size) {
      if (ready || seen++ % sampleEvery != 0 || size > bytes) {
        return;
      }
      if (sample == nullptr) {
        void *memory = mmap(nullptr, sampleBytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (memory == MAP_FAILED) {
          return;
        }
        sample = static_cast<char *>(memory);
      }

      if (sampleUsed + size <= sampleBytes && sampleCount < maxSamples) {
        memcpy(sample + sampleUsed, raw, size);
        sampleUsed += size;
        sampleCount++;
        ends[sampleCount] = uint32_t(sampleUsed);
        return;
      }
      choose();
      dropSample();
    }


    // Pack `size` bytes of `raw` into `out`, with the acceleration of LZ4. Returns the packed size,
    // or 0 if it does not fit.
    size_t pack(const char *raw, size_t size, char *out, size_t capacity, int acceleration) {
      LZ4_resetStream_fast(&state);
      LZ4_attach_dictionary(&state, &prepared);
      int packed = LZ4_compress_fast_continue(&state, raw, out, int(size), int(capacity),
                                              acceleration);
      return packed > 0 ? size_t(packed) : 0;
    }


    // Unpack a record. Returns its raw size, or a negative value if the bytes are not valid.
    int unpack(const char *in, size_t packed, char *raw, size_t capacity) const {
      return LZ4_decompress_safe_usingDict(in, raw, int(packed), int(capacity), dictionary,
                                           int(bytes));
    }


   private:
    static constexpr uint32_t maxSamples = 4096;
    // One of this many records goes to the sample, so that it covers a longer time.
    static constexpr uint32_t sampleEvery = 16;
    static constexpr size_t candidates = 8;
    static constexpr uint32_t tests = 256;
    static constexpr size_t minSample = (candidates + 1) * bytes;

    size_t sampleBytes = minSample;
    bool ready = false;
    uint32_t seen = 0;
    char dictionary[bytes];
    LZ4_stream_t prepared;
    LZ4_stream_t state;

    // The sample: the raw bytes of `sampleCount` records. Record i ends at ends[i + 1].
    char *sample = nullptr;
    size_t sampleUsed = 0;
    uint32_t sampleCount = 0;
    uint32_t ends[maxSamples + 1];


    void dropSample() {
      if (sample != nullptr) {
        munmap(sample, sampleBytes);
      }
      sample = nullptr;
      sampleUsed = 0;
      sampleCount = 0;
      ends[0] = 0;
    }


    void load(const char *from) {
      memcpy(dictionary, from, bytes);
      LZ4_initStream(&prepared, sizeof(prepared));
      LZ4_loadDict(&prepared, dictionary, int(bytes));
    }


    void choose() {
      if (sampleUsed < candidates * bytes) {
        return;
      }
      LZ4_initStream(&state, sizeof(state));

      static char out[LZ4_COMPRESSBOUND(bytes)];
      size_t spacing = (sampleUsed - bytes) / (candidates - 1);
      size_t best = 0;
      size_t bestPacked = SIZE_MAX;
      for (size_t i = 0; i < candidates; i++) {
        load(sample + i * spacing);
        size_t packed = 0;
        for (uint32_t test = 0; test < tests; test++) {
          uint32_t record = uint32_t(uint64_t(test) * sampleCount / tests);
          packed += pack(sample + ends[record], ends[record + 1] - ends[record], out,
                         sizeof(out), 1);
        }
        if (packed < bestPacked) {
          bestPacked = packed;
          best = i;
        }
      }
      load(sample + best * spacing);
      ready = true;
    }
  };

}  // namespace alaska::vm
