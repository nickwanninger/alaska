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

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace alaska::vm {

  // A codec for the small records of the store. It uses what the VM knows about the bytes: they
  // are 8-byte words, many are zero, and some are handles to other members of the same record.
  // LZ4 finds little in a record of a few hundred bytes, and has to search for it.
  //
  // The packed form has one 4-bit tag for each word, then the data of each word in order:
  //
  //   Zero                none        Same      none (the word before)
  //   Small               1 byte      Int32     4 bytes
  //   Repeat              1 byte      Plain     8 bytes
  //   Mask                a mask byte, then the nonzero bytes
  //   Member              1 byte: the index of the member that the handle names
  //   Handle              4 bytes: the handle ID
  //   MemberOffset, HandleOffset      the same, then 1 byte: the offset in the object
  //
  // `hids` are the handle IDs of the members. unpack needs the list of pack: the same IDs in the
  // same order. Both ignore bits 31:30 of an entry.
  struct WordCodec {
    enum Tag : uint8_t {
      Zero,
      Same,
      Small,
      Int32,
      Repeat,
      Mask,
      Plain,
      Member,
      MemberOffset,
      Handle,
      HandleOffset
    };

    static constexpr uint32_t hidMask = (1u << 30) - 1;

    // The most bytes that pack writes for `bytes` of input. The last one is scratch: pack tries the
    // mask form of a word, up to 9 bytes, before it takes the plain form.
    static constexpr size_t bound(size_t bytes) { return (bytes / 8 + 1) / 2 + bytes + 1; }


    // Pack `bytes` (a multiple of 8) into `out`. Returns the packed size.
    static size_t pack(const uint32_t *hids, uint32_t count, const char *raw, size_t bytes,
                       char *out) {
      size_t words = bytes / 8;
      auto *tags = reinterpret_cast<uint8_t *>(out);
      uint8_t *data = tags + (words + 1) / 2;
      memset(tags, 0, data - tags);

      uint64_t previous = 0;
      for (size_t i = 0; i < words; i++) {
        uint64_t word;
        memcpy(&word, raw + 8 * i, 8);
        Tag tag = packWord(hids, count, word, previous, data);
        tags[i / 2] |= uint8_t(tag << (4 * (i % 2)));
        previous = word;
      }
      return data - tags;
    }


    // Restore `bytes` of raw data from `in`.
    static void unpack(const uint32_t *hids, const char *in, char *raw, size_t bytes) {
      size_t words = bytes / 8;
      auto *tags = reinterpret_cast<const uint8_t *>(in);
      const uint8_t *data = tags + (words + 1) / 2;

      uint64_t word = 0;
      for (size_t i = 0; i < words; i++) {
        word = unpackWord(hids, Tag((tags[i / 2] >> (4 * (i % 2))) & 15), word, data);
        memcpy(raw + 8 * i, &word, 8);
      }
    }


   private:
    // A handle has the top bits 10, the ID in bits 61:32, and the offset below.
    static bool isHandle(uint64_t word) { return word >> 62 == 2; }

    static uint64_t handleOf(uint32_t hid) { return 2UL << 62 | uint64_t(hid & hidMask) << 32; }


    // Append the data of one word at `data`, and return its tag.
    static Tag packWord(const uint32_t *hids, uint32_t count, uint64_t word, uint64_t previous,
                        uint8_t *&data) {
      if (word == 0) {
        return Zero;
      }
      if (word == previous) {
        return Same;
      }
      if (word < 256) {
        *data++ = uint8_t(word);
        return Small;
      }
      if (word >> 32 == 0) {
        memcpy(data, &word, 4);
        data += 4;
        return Int32;
      }
      if (word == (word & 0xff) * 0x0101010101010101UL) {
        *data++ = uint8_t(word);
        return Repeat;
      }

      if (isHandle(word) && uint32_t(word) < 256) {
        uint32_t hid = uint32_t(word >> 32) & hidMask;
        uint32_t member = 0;
        uint32_t limit = count < 256 ? count : 256;
        while (member < limit && (hids[member] & hidMask) != hid) {
          member++;
        }
        bool found = member < limit;
        if (found) {
          *data++ = uint8_t(member);
        } else {
          memcpy(data, &hid, 4);
          data += 4;
        }
        if (uint8_t offset = uint8_t(word)) {
          *data++ = offset;
          return found ? MemberOffset : HandleOffset;
        }
        return found ? Member : Handle;
      }

      // The mask form takes 1 + (nonzero bytes), so it needs two zero bytes to win.
      uint8_t mask = 0;
      uint8_t *end = data + 1;
      for (int i = 0; i < 8; i++) {
        uint8_t byte = uint8_t(word >> (8 * i));
        *end = byte;
        end += byte != 0;
        mask |= uint8_t(uint8_t(byte != 0) << i);
      }
      if (end - data < 8) {
        *data = mask;
        data = end;
        return Mask;
      }
      memcpy(data, &word, 8);
      data += 8;
      return Plain;
    }


    static uint64_t unpackWord(const uint32_t *hids, Tag tag, uint64_t previous,
                               const uint8_t *&data) {
      uint64_t word = 0;
      switch (tag) {
        case Zero:
          return 0;
        case Same:
          return previous;
        case Small:
          return *data++;
        case Int32:
          memcpy(&word, data, 4);
          data += 4;
          return word;
        case Repeat:
          return *data++ * 0x0101010101010101UL;
        case Mask: {
          uint8_t mask = *data++;
          while (mask) {
            word |= uint64_t(*data++) << (8 * __builtin_ctz(mask));
            mask &= uint8_t(mask - 1);
          }
          return word;
        }
        case Plain:
          memcpy(&word, data, 8);
          data += 8;
          return word;
        case Member:
        case MemberOffset:
          word = handleOf(hids[*data++]);
          break;
        case Handle:
        case HandleOffset: {
          uint32_t hid;
          memcpy(&hid, data, 4);
          data += 4;
          word = handleOf(hid);
          break;
        }
      }
      if (tag == MemberOffset || tag == HandleOffset) {
        word |= *data++;
      }
      return word;
    }
  };

}  // namespace alaska::vm
