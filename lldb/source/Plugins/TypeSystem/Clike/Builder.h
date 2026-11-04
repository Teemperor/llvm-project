//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-enumerations.h"

#include <cstdint>
#include <optional>

namespace lldb_private {

class TypeSystemClike;

namespace clike {

/// The mutating interface used to populate a TypeSystemClike (e.g. by the DWARF
/// parser). This is the only way to reach the mutating API: a caller that wants
/// to change the type system must name a Builder.
///
/// Not thread safe, and it does not make itself so: every mutation path into a
/// TypeSystemClike today runs single-threaded, either because the caller
/// already holds the Module mutex (the DWARF parser) or because it is only
/// reached from the driver thread.
class Builder {
public:
  explicit Builder(TypeSystemClike &ts);

  Builder(const Builder &) = delete;
  Builder &operator=(const Builder &) = delete;

  // Type creation.
  CompilerType GetBuiltinType(llvm::StringRef name,
                              std::optional<uint64_t> byte_size,
                              lldb::Encoding encoding, lldb::Format format);

private:
  TypeSystemClike &m_ts;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILDER_H
