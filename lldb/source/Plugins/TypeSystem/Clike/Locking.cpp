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
/// Which instances' locks this thread currently holds, and in which mode, so
/// LockSet can tell a harmless nested acquisition from one that will deadlock.
///
/// Worth the bookkeeping because the platform hides both cases rather than
/// exposing them: llvm::sys::RWMutex is pthread_rwlock_t on Darwin
/// (LLVM_USE_RW_MUTEX_IMPL, see llvm/Support/RWMutex.h), pthread_rwlock_rdlock
/// / _wrlock return EDEADLK when the calling thread already holds the write
/// lock, and SmartRWMutex discards that error -- so a re-entrant acquisition
/// here silently does not lock and execution carries on with no mutual
/// exclusion at all, while the same code deadlocks on a host where RWMutex is
/// std::shared_mutex. Neither shows up as a test failure, so these checks are
/// the only thing keeping the locking discipline honest.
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
    // Nested acquisition of a lock this thread already holds is harmless
    // *provided* it already holds it at least as strongly: the access being
    // asked for is already ours, so skip it rather than re-take it (which the
    // mutex cannot express). This happens for real and legitimately -- a query
    // holding the write lock hands a CompilerType to a data formatter or to the
    // Objective-C runtime, which calls back in through the public API.
    if (std::optional<bool> held = HeldModeByThisThread(ts)) {
      assert((!exclusive || *held) &&
             "cannot upgrade a reader lock this thread already holds to a "
             "writer lock -- the outer entry point has to take the write lock");
      continue;
    }
    // Taking a *new* lock while already holding one ordered after it runs the
    // global order backwards, which is the cycle the ordering exists to
    // prevent. The fix is never to lock here: it is for the outer entry point
    // to have included this instance in its own set (see GetLockOrder) and for
    // this code to reach it through a non-locking entry point.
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
