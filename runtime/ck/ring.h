#pragma once

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

namespace ck {

  // A FIFO with a fixed capacity. The constructor maps the memory once (lazily
  // backed by the kernel), and push and pop never allocate. T must be trivially
  // copyable.
  template <typename T>
  class ring {
   private:
    T *m_items = nullptr;
    size_t m_capacity = 0;
    size_t m_head = 0;  // index of the oldest item
    size_t m_count = 0;

   public:
    explicit ring(size_t capacity)
        : m_capacity(capacity) {
      if (capacity == 0) return;
      void *p = mmap(nullptr, capacity * sizeof(T), PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
      if (p == MAP_FAILED) {
        perror("ck::ring: mmap");
        abort();
      }
      m_items = (T *)p;
    }

    ~ring(void) {
      if (m_items) munmap(m_items, m_capacity * sizeof(T));
    }

    ring(const ring &) = delete;
    ring &operator=(const ring &) = delete;

    size_t capacity(void) const { return m_capacity; }
    size_t size(void) const { return m_count; }
    bool is_empty(void) const { return m_count == 0; }
    bool is_full(void) const { return m_count == m_capacity; }

    // Add an item at the back. The ring must not be full.
    void push(const T &value) {
      m_items[(m_head + m_count) % m_capacity] = value;
      m_count++;
    }

    // Remove and return the oldest item. The ring must not be empty.
    T pop(void) {
      T value = m_items[m_head];
      m_head = (m_head + 1) % m_capacity;
      m_count--;
      return value;
    }

    // The oldest item. The ring must not be empty.
    const T &peek(void) const { return m_items[m_head]; }
  };

}  // namespace ck
