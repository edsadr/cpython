// Sets and maps of object pointers for the heap walks (heap.cc, snapshot.cc).
#pragma once

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <cstdint>
#include <vector>

namespace nsolid::py {

inline size_t HashPointer(const void* p) {
  uint64_t x = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p) >> 4);
  x *= 0x9E3779B97F4A7C15ull;
  return static_cast<size_t>(x ^ (x >> 32));
}

// Pointers, each once: open addressing, at most half full, so 16 to 32 bytes
// an object, where std::unordered_set takes 40 or more.
class PointerSet {
 public:
  // False if p was there already. Throws std::bad_alloc.
  bool Insert(PyObject* p) {
    if ((size_ + 1) * 2 > slots_.size()) Grow();
    const size_t mask = slots_.size() - 1;
    for (size_t i = HashPointer(p) & mask;; i = (i + 1) & mask) {
      if (slots_[i] == p) return false;
      if (slots_[i] == nullptr) {
        slots_[i] = p;
        size_++;
        return true;
      }
    }
  }

  size_t size() const { return size_; }

  // Room for n without growing. Throws std::bad_alloc.
  void Reserve(size_t n) {
    size_t slots = 1024;
    while (slots < n * 2) slots <<= 1;
    if (slots > slots_.size()) {
      std::vector<PyObject*> old(slots, nullptr);
      old.swap(slots_);
      size_ = 0;
      for (PyObject* p : old) {
        if (p != nullptr) Insert(p);
      }
    }
  }

 private:
  void Grow() { Reserve(slots_.empty() ? 512 : slots_.size()); }

  std::vector<PyObject*> slots_;
  size_t size_ = 0;
};

// Pointer to index, for pointers added once each: open addressing, at most
// half full.
class PointerIndex {
 public:
  static constexpr uint32_t kNone = UINT32_MAX;

  // Throws std::bad_alloc.
  explicit PointerIndex(size_t n) {
    size_t slots = 1024;
    while (slots < n * 2) slots <<= 1;
    keys_.assign(slots, nullptr);
    values_.assign(slots, kNone);
  }

  void Add(const void* p, uint32_t v) {
    const size_t mask = keys_.size() - 1;
    size_t i = HashPointer(p) & mask;
    while (keys_[i] != nullptr && keys_[i] != p) i = (i + 1) & mask;
    keys_[i] = p;
    values_[i] = v;
  }

  uint32_t Find(const void* p) const {
    const size_t mask = keys_.size() - 1;
    for (size_t i = HashPointer(p) & mask; keys_[i] != nullptr; i = (i + 1) & mask) {
      if (keys_[i] == p) return values_[i];
    }
    return kNone;
  }

 private:
  std::vector<const void*> keys_;
  std::vector<uint32_t> values_;
};

}  // namespace nsolid::py
