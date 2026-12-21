//===- MmapBuffer.h - Phase-scoped anonymous mmap buffers -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Provides lightweight anonymous mmap-backed buffers and bump arenas for
// phase-scoped linker data. Unlike malloc/free (which allocators often retain
// in thread magazines or MADV_FREE_REUSABLE pools that still count toward
// peak RSS), munmap() immediately returns physical pages to the OS before
// subsequent linker phases allocate.
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COMMON_MMAP_BUFFER_H
#define LLD_COMMON_MMAP_BUFFER_H

#include "llvm/Support/AllocatorBase.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemAlloc.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#if !_WIN32
#include <cerrno>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace lld {

class MmapRegion {
public:
  MmapRegion() = default;
  explicit MmapRegion(size_t bytes) { allocate(bytes); }
  MmapRegion(const MmapRegion &) = delete;
  MmapRegion &operator=(const MmapRegion &) = delete;
  MmapRegion(MmapRegion &&other) noexcept
      : base(std::exchange(other.base, nullptr)),
        mappedSize(std::exchange(other.mappedSize, 0)),
        usedSize(std::exchange(other.usedSize, 0)),
        isHeap(std::exchange(other.isHeap, false)) {}
  MmapRegion &operator=(MmapRegion &&other) noexcept {
    if (this != &other) {
      reset();
      base = std::exchange(other.base, nullptr);
      mappedSize = std::exchange(other.mappedSize, 0);
      usedSize = std::exchange(other.usedSize, 0);
      isHeap = std::exchange(other.isHeap, false);
    }
    return *this;
  }
  ~MmapRegion() { reset(); }

  void allocate(size_t bytes) {
    if (bytes <= mappedSize) {
      usedSize = bytes;
      return;
    }
    reset();
    if (bytes == 0)
      return;
#if !_WIN32
    static const size_t pageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    size_t aligned = llvm::alignTo(bytes, pageSize ? pageSize : 4096);
    void *p = ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p != MAP_FAILED) {
      base = static_cast<uint8_t *>(p);
      mappedSize = aligned;
      usedSize = bytes;
      return;
    }
#endif
    base = new uint8_t[bytes];
    mappedSize = bytes;
    usedSize = bytes;
    isHeap = true;
  }

  void reset() {
    if (!base)
      return;
#if !_WIN32
    if (!isHeap)
      ::munmap(base, mappedSize);
    else
      delete[] base;
#else
    delete[] base;
#endif
    base = nullptr;
    mappedSize = 0;
    usedSize = 0;
    isHeap = false;
  }

  uint8_t *data() const { return base; }
  size_t size() const { return usedSize; }
  size_t capacity() const { return mappedSize; }
  bool empty() const { return usedSize == 0; }

private:
  uint8_t *base = nullptr;
  size_t mappedSize = 0;
  size_t usedSize = 0;
  bool isHeap = false;
};

// Thread-safe bump arena backed by anonymous mmap slabs that are immediately
// unmapped on reset() / destruction.
class MmapBumpArena {
public:
  explicit MmapBumpArena(size_t defaultSlabSize = 1024 * 1024)
      : slabSize(defaultSlabSize) {}
  MmapBumpArena(const MmapBumpArena &) = delete;
  MmapBumpArena &operator=(const MmapBumpArena &) = delete;
  ~MmapBumpArena() { reset(); }

  uint8_t *allocate(size_t bytes, size_t align = 8) {
    if (bytes == 0)
      return nullptr;
    std::lock_guard<std::mutex> lk(mu);
    if (slabs.empty()) {
      slabs.emplace_back(std::max(slabSize, bytes + align));
      curOff = 0;
    }
    size_t alignedOff = llvm::alignTo(curOff, align);
    if (alignedOff + bytes > slabs.back().capacity()) {
      slabs.emplace_back(std::max(slabSize, bytes + align));
      alignedOff = 0;
    }
    uint8_t *p = slabs.back().data() + alignedOff;
    curOff = alignedOff + bytes;
    return p;
  }

  void reset() {
    std::lock_guard<std::mutex> lk(mu);
    slabs.clear();
    curOff = 0;
  }

private:
  std::mutex mu;
  size_t slabSize;
  size_t curOff = 0;
  std::vector<MmapRegion> slabs;
};

// Allocator compatible with llvm::BumpPtrAllocatorImpl /
// SpecificBumpPtrAllocator that maps/unmaps slabs directly via mmap/munmap.
class MmapSlabAllocator : public llvm::AllocatorBase<MmapSlabAllocator> {
public:
  void Reset() {}

  LLVM_ATTRIBUTE_RETURNS_NONNULL void *Allocate(size_t size, size_t alignment) {
#if !_WIN32
    static const size_t pageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    size_t ps = pageSize ? pageSize : 4096;
    if (alignment <= ps) {
      size_t aligned = llvm::alignTo(size, ps);
      void *p = ::mmap(nullptr, aligned, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANON, -1, 0);
      if (p != MAP_FAILED)
        return p;
      void *heapPtr = llvm::allocate_buffer(size, alignment);
      auto &reg = getHeapFallbackRegistry();
      std::lock_guard<std::mutex> lk(reg.mu);
      reg.ptrs.push_back(heapPtr);
      reg.hasAny.store(true, std::memory_order_release);
      return heapPtr;
    }
#endif
    return llvm::allocate_buffer(size, alignment);
  }
  using AllocatorBase<MmapSlabAllocator>::Allocate;

  void Deallocate(const void *ptr, size_t size, size_t alignment) {
#if !_WIN32
    static const size_t pageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    size_t ps = pageSize ? pageSize : 4096;
    if (alignment <= ps) {
      auto &reg = getHeapFallbackRegistry();
      if (LLVM_UNLIKELY(reg.hasAny.load(std::memory_order_acquire))) {
        std::lock_guard<std::mutex> lk(reg.mu);
        for (size_t i = 0, e = reg.ptrs.size(); i != e; ++i) {
          if (reg.ptrs[i] == ptr) {
            reg.ptrs[i] = reg.ptrs.back();
            reg.ptrs.pop_back();
            if (reg.ptrs.empty())
              reg.hasAny.store(false, std::memory_order_release);
            llvm::deallocate_buffer(const_cast<void *>(ptr), size, alignment);
            return;
          }
        }
      }
      size_t aligned = llvm::alignTo(size, ps);
      ::munmap(const_cast<void *>(ptr), aligned);
      return;
    }
#endif
    llvm::deallocate_buffer(const_cast<void *>(ptr), size, alignment);
  }
  using AllocatorBase<MmapSlabAllocator>::Deallocate;

private:
#if !_WIN32
  struct HeapFallbackRegistry {
    std::atomic<bool> hasAny{false};
    std::mutex mu;
    std::vector<const void *> ptrs;
  };
  static HeapFallbackRegistry &getHeapFallbackRegistry() {
    static HeapFallbackRegistry reg;
    return reg;
  }
#endif
};

// Lightweight read-only file mapping that immediately unmaps on reset() or
// destruction so chunked input parsing never retains full object files in RSS
// and never faults untouched sections (such as deferred .text).
class MappedFileView {
public:
  MappedFileView() = default;
  MappedFileView(const MappedFileView &) = delete;
  MappedFileView &operator=(const MappedFileView &) = delete;
  MappedFileView(MappedFileView &&other) noexcept
      : base(std::exchange(other.base, nullptr)),
        len(std::exchange(other.len, 0)),
        isMmap(std::exchange(other.isMmap, false)) {}
  MappedFileView &operator=(MappedFileView &&other) noexcept {
    if (this != &other) {
      reset();
      base = std::exchange(other.base, nullptr);
      len = std::exchange(other.len, 0);
      isMmap = std::exchange(other.isMmap, false);
    }
    return *this;
  }
  ~MappedFileView() { reset(); }

  // Takes ownership of fd and closes it before returning.
  bool mapFd(int fd, size_t fileSize) {
    reset();
#if !_WIN32
    if (fd < 0)
      return false;
    if (fileSize == 0) {
      ::close(fd);
      return true;
    }
    void *p = ::mmap(nullptr, fileSize, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
      ::close(fd);
      base = static_cast<uint8_t *>(p);
      len = fileSize;
      isMmap = true;
      return true;
    }
    auto *buf = new uint8_t[fileSize];
    size_t done = 0;
    bool ok = true;
    while (done < fileSize) {
      ssize_t n = ::pread(fd, buf + done, fileSize - done,
                          static_cast<off_t>(done));
      if (n < 0) {
        if (errno == EINTR)
          continue;
        ok = false;
        break;
      }
      if (n == 0) {
        ok = false;
        break;
      }
      done += static_cast<size_t>(n);
    }
    ::close(fd);
    if (!ok) {
      delete[] buf;
      return false;
    }
    base = buf;
    len = fileSize;
    isMmap = false;
    return true;
#else
    (void)fd;
    (void)fileSize;
    return false;
#endif
  }

  void reset() {
    if (!base)
      return;
#if !_WIN32
    if (isMmap)
      ::munmap(base, len);
    else
      delete[] base;
#else
    delete[] base;
#endif
    base = nullptr;
    len = 0;
    isMmap = false;
  }

  const uint8_t *data() const { return base; }
  size_t size() const { return len; }

private:
  uint8_t *base = nullptr;
  size_t len = 0;
  bool isMmap = false;
};

} // namespace lld

#endif
