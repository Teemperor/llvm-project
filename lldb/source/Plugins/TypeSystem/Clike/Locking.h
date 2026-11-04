//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_LOCKING_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_LOCKING_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"

#include <optional>
#include <utility>

namespace lldb_private {
class TypeSystemClike;

namespace clike {

/// A lock held on a whole set of TypeSystemClike instances at once, taken in
/// ascending instance address so that overlapping sets can never deadlock.
/// Released in reverse order. See the locking note in TypeSystemClike.h.
class LockSet {
public:
  LockSet() = default;
  /// Locks every instance in \p ordered, which MUST already be sorted by
  /// ascending address and free of duplicates (GetLockOrder guarantees
  /// both). \p exclusive selects a writer or a reader lock; the same choice
  /// applies to every instance in the set.
  LockSet(llvm::ArrayRef<TypeSystemClike *> ordered, bool exclusive);
  ~LockSet() { Release(); }

  LockSet(LockSet &&other)
      : m_locked(std::move(other.m_locked)), m_exclusive(other.m_exclusive) {
    other.m_locked.clear();
  }
  LockSet &operator=(LockSet &&other) {
    if (this != &other) {
      Release();
      m_locked = std::move(other.m_locked);
      m_exclusive = other.m_exclusive;
      other.m_locked.clear();
    }
    return *this;
  }
  LockSet(const LockSet &) = delete;
  LockSet &operator=(const LockSet &) = delete;

  /// Whether this lock covers \p ts. Used to assert that a query never
  /// reaches an instance it did not lock -- the check that would otherwise
  /// only show up as a rare data race.
  bool Covers(const TypeSystemClike *ts) const {
    return llvm::is_contained(m_locked, ts);
  }

private:
  void Release();

  /// The instances actually locked, in acquisition (ascending address)
  /// order. Almost always exactly one, so this stays on the stack.
  llvm::SmallVector<TypeSystemClike *, 4> m_locked;
  bool m_exclusive = false;
};

/// A pointer borrowed under a LockSet: the lock lives exactly as long as the
/// borrow. Move-only -- a borrow is always confined to the one query method
/// that took it.
template <typename PtrT> class LockedIn {
public:
  LockedIn() = default;
  LockedIn(LockSet locks, PtrT ptr) : m_locks(std::move(locks)), m_ptr(ptr) {}

  LockedIn(LockedIn &&) = default;
  LockedIn &operator=(LockedIn &&) = default;
  LockedIn(const LockedIn &) = delete;
  LockedIn &operator=(const LockedIn &) = delete;

  PtrT operator->() const { return m_ptr; }
  decltype(auto) operator*() const { return *m_ptr; }
  PtrT get() const { return m_ptr; }
  explicit operator bool() const { return m_ptr != nullptr; }

  /// The locks held for this borrow, for asserting coverage as the query
  /// walks onto types owned by other instances.
  const LockSet &GetLocks() const { return m_locks; }

private:
  LockSet m_locks;
  PtrT m_ptr = nullptr;
};

/// The mode this thread currently holds \p ts's lock in (true for a writer,
/// false for a reader lock), or std::nullopt if it doesn't hold it. Only
/// tracked in builds with assertions: always std::nullopt otherwise, so this
/// is only meant for use in asserts.
std::optional<bool> HeldModeByThisThread(const TypeSystemClike *ts);

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_LOCKING_H
