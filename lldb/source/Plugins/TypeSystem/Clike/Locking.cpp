//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Locking.h"

#include "TypeSystemClike.h"

#include "llvm/Support/ErrorHandling.h"

#include <cassert>
#include <optional>

using namespace lldb_private;
using namespace lldb_private::clike;

namespace {
/// Which instances' locks this thread holds and in which mode, so LockSet can
/// tell harmless nested acquisitions from deadlocking ones. On Darwin a
/// re-entrant RWMutex acquisition silently doesn't lock (SmartRWMutex drops
/// EDEADLK) while it deadlocks elsewhere, so only these checks catch it.
#ifndef NDEBUG
struct HeldLock {
  const TypeSystemClike *ts;
  bool exclusive;
};
thread_local llvm::SmallVector<HeldLock, 8> g_thread_held_locks;

/// Whether this thread holds a lock on an instance ordered *after* \p ts, so
/// that acquiring \p ts now would take the global order backwards.
bool HoldsLockOrderedAfter(const TypeSystemClike *ts) {
  for (const HeldLock &held : g_thread_held_locks)
    if (held.ts > ts)
      return true;
  return false;
}
void NoteLockAcquired(const TypeSystemClike *ts, bool exclusive) {
  g_thread_held_locks.push_back({ts, exclusive});
}
void NoteLockReleased(const TypeSystemClike *ts) {
  for (auto it = g_thread_held_locks.rbegin(); it != g_thread_held_locks.rend();
       ++it)
    if (it->ts == ts) {
      g_thread_held_locks.erase(std::next(it).base());
      return;
    }
  llvm_unreachable("releasing a lock this thread never acquired");
}
#else
bool HoldsLockOrderedAfter(const TypeSystemClike *) { return false; }
void NoteLockAcquired(const TypeSystemClike *, bool) {}
void NoteLockReleased(const TypeSystemClike *) {}
#endif
} // namespace

std::optional<bool>
lldb_private::clike::HeldModeByThisThread(const TypeSystemClike *ts) {
#ifndef NDEBUG
  for (const HeldLock &held : g_thread_held_locks)
    if (held.ts == ts)
      return held.exclusive;
#else
  (void)ts;
#endif
  return std::nullopt;
}

LockSet::LockSet(llvm::ArrayRef<TypeSystemClike *> ordered, bool exclusive)
    : m_exclusive(exclusive) {
  m_locked.reserve(ordered.size());
  for (TypeSystemClike *ts : ordered) {
    assert((m_locked.empty() || m_locked.back() < ts) &&
           "lock order must be strictly ascending by address -- that single "
           "global order is what keeps overlapping sets deadlock-free");
    // Nested acquisition is harmless if this thread already holds the lock at
    // least as strongly, so skip it. This legitimately happens when a query
    // hands a CompilerType to a formatter or the ObjC runtime, which calls back
    // in.
    if (std::optional<bool> held = HeldModeByThisThread(ts)) {
      assert((!exclusive || *held) &&
             "cannot upgrade a reader lock this thread already holds to a "
             "writer lock -- the outer entry point has to take the write lock");
      continue;
    }
    // Taking a new lock while holding one ordered after it reverses the global
    // order. Instead, the outer entry point must include this instance in its
    // set (see GetLockOrder) and reach it through a non-locking entry point.
    assert(!HoldsLockOrderedAfter(ts) &&
           "acquiring this instance's lock would take the global lock order "
           "backwards -- see TypeSystemClike::GetLockOrder");
    if (exclusive)
      ts->m_mutex.lock();
    else
      ts->m_mutex.lock_shared();
    // Recorded only after the lock is held, so Release() unlocks exactly what
    // was acquired even if a lock throws.
    m_locked.push_back(ts);
    NoteLockAcquired(ts, exclusive);
  }
}

void LockSet::Release() {
  // Reverse order, mirroring how nested scoped locks unwind.
  for (TypeSystemClike *ts : llvm::reverse(m_locked)) {
    NoteLockReleased(ts);
    if (m_exclusive)
      ts->m_mutex.unlock();
    else
      ts->m_mutex.unlock_shared();
  }
  m_locked.clear();
}
