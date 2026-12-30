//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_PDBRECORDLAYOUT_H
#define LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_PDBRECORDLAYOUT_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-enumerations.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <map>
#include <memory>

namespace lldb_private {
namespace npdb {

/// Reconstructs the anonymous structs and unions of a record from the offsets
/// of its fields. MSVC doesn't describe them in the PDB, but lists their
/// fields as fields of the enclosing record. The result is likely not the
/// original nesting of the members, but it preserves their layout.
struct PdbRecordLayout {
  struct Member;
  using MemberUP = std::unique_ptr<Member>;

  struct Member {
    enum Kind { Field, Struct, Union } kind;
    // Following are only used for field.
    llvm::StringRef name;
    uint64_t bit_offset;
    uint64_t bit_size;
    CompilerType type;
    lldb::AccessType access;
    uint32_t bitfield_width;
    /// Index of the member inside the LF_FIELDLIST.
    uint32_t original_index = 0;
    // Following are Only used for struct or union.
    uint64_t base_offset;
    llvm::SmallVector<MemberUP, 1> fields;

    Member() = default;
    Member(Kind kind)
        : kind(kind), name(), bit_offset(0), bit_size(0), type(),
          access(lldb::eAccessPublic), bitfield_width(0), base_offset(0) {}
    Member(llvm::StringRef name, uint64_t bit_offset, uint64_t bit_size,
           CompilerType type, lldb::AccessType access, uint32_t bitfield_width,
           uint32_t original_index)
        : kind(Field), name(name), bit_offset(bit_offset), bit_size(bit_size),
          type(type), access(access), bitfield_width(bitfield_width),
          original_index(original_index), base_offset(0) {}
    void ConvertToStruct() {
      kind = Struct;
      base_offset = bit_offset;
      fields.push_back(std::make_unique<Member>(name, bit_offset, bit_size,
                                                type, access, bitfield_width,
                                                original_index));
      name = llvm::StringRef();
      type = CompilerType();
      access = lldb::eAccessPublic;
      bit_offset = bit_size = bitfield_width = 0;
      // Keep original_index.
    }

    void RestoreOriginalOrder();
  };

  // Top level record.
  Member record;
  uint64_t start_offset = UINT64_MAX;
  std::map<uint64_t, llvm::SmallVector<MemberUP, 1>> fields_map;
  void CollectMember(llvm::StringRef name, uint64_t offset, uint64_t field_size,
                     CompilerType type, lldb::AccessType access,
                     uint64_t bitfield_width, uint32_t member_index);
  void ConstructRecord();
};

} // namespace npdb
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_SYMBOLFILE_NATIVEPDB_PDBRECORDLAYOUT_H
