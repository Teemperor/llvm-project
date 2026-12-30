//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "PdbRecordLayout.h"

#include "llvm/ADT/STLExtras.h"

#include <cassert>
#include <limits>
#include <vector>

using namespace lldb_private;
using namespace lldb_private::npdb;

void PdbRecordLayout::Member::RestoreOriginalOrder() {
  llvm::stable_sort(fields, [](const MemberUP &lhs, const MemberUP &rhs) {
    return std::tie(lhs->original_index, lhs->bit_offset) <
           std::tie(rhs->original_index, rhs->bit_offset);
  });

  for (MemberUP &field : fields)
    field->RestoreOriginalOrder();
}

void PdbRecordLayout::CollectMember(llvm::StringRef name, uint64_t offset,
                                    uint64_t field_size, CompilerType type,
                                    lldb::AccessType access,
                                    uint64_t bitfield_width,
                                    uint32_t member_index) {
  fields_map[offset].push_back(std::make_unique<Member>(
      name, offset, field_size, type, access, bitfield_width, member_index));
  if (start_offset > offset)
    start_offset = offset;
}

void PdbRecordLayout::ConstructRecord() {
  // For anonymous unions in a struct, msvc generated pdb doesn't have the
  // entity for that union. So, we need to construct anonymous union and struct
  // based on field offsets. The final AST is likely not matching the exact
  // original AST, but the memory layout is preseved.
  // After we collecting all fields in visitKnownMember, we have all fields in
  // increasing offset order in m_fields. Since we are iterating in increase
  // offset order, if the current offset is equal to m_start_offset, we insert
  // it as direct field of top level record. If the current offset is greater
  // than m_start_offset, we should be able to find a field in end_offset_map
  // whose end offset is less than or equal to current offset. (if not, it might
  // be missing field info. We will ignore the field in this case. e.g. Field A
  // starts at 0 with size 4 bytes, and Field B starts at 2 with size 4 bytes.
  // Normally, there must be something which ends at/before 2.) Then we will
  // append current field to the end of parent record. If parent is struct, we
  // can just grow it. If parent is a field, it's a field inside an union. We
  // convert it into an anonymous struct containing old field and new field.

  // The end offset to a vector of field/struct that ends at the offset.
  std::map<uint64_t, std::vector<Member *>> end_offset_map;
  auto is_last_end_offset = [&](auto it) {
    return it != end_offset_map.end() && ++it == end_offset_map.end();
  };

  for (auto &pair : fields_map) {
    uint64_t offset = pair.first;
    auto &fields = pair.second;
    assert(offset >= start_offset);
    Member *parent = &record;
    if (offset > start_offset) {
      // Find the field with largest end offset that is <= offset. If it's less
      // than offset, it indicates there are padding bytes between end offset
      // and offset.
      assert(!end_offset_map.empty());
      auto iter = end_offset_map.lower_bound(offset);
      if (iter == end_offset_map.end())
        --iter;
      else if (iter->first > offset) {
        if (iter == end_offset_map.begin())
          continue;
        --iter;
      }
      if (iter->second.empty())
        continue;

      // If the new fields come after the already added ones
      // without overlap, go back to the root.
      if (iter->first <= offset && is_last_end_offset(iter)) {
        if (record.kind == Member::Struct) {
          parent = &record;
        } else {
          assert(record.kind == Member::Union &&
                 "Current record must be a union");
          assert(!record.fields.empty());
          // For unions, append the field to the last struct
          parent = record.fields.back().get();
        }
      } else {
        parent = iter->second.back();
        iter->second.pop_back();
      }
    }
    // If it's a field, then the field is inside a union, so we can safely
    // increase its size by converting it to a struct to hold multiple fields.
    if (parent->kind == Member::Field)
      parent->ConvertToStruct();

    if (fields.size() == 1) {
      uint64_t end_offset = offset + fields.back()->bit_size;
      parent->fields.push_back(std::move(fields.back()));
      if (parent->kind == Member::Struct) {
        end_offset_map[end_offset].push_back(parent);
      } else {
        assert(parent == &record &&
               "If parent is union, it must be the top level record.");
        end_offset_map[end_offset].push_back(parent->fields.back().get());
      }
    } else {
      if (parent->kind == Member::Struct) {
        parent->fields.push_back(std::make_unique<Member>(Member::Union));
        parent = parent->fields.back().get();
        parent->original_index = std::numeric_limits<uint32_t>::max();
        parent->bit_offset = offset;
      } else {
        assert(parent == &record &&
               "If parent is union, it must be the top level record.");
      }
      for (auto &field : fields) {
        int64_t bit_size = field->bit_size;
        // Use the lowest index of the union members.
        parent->original_index =
            std::min(parent->original_index, field->original_index);
        parent->fields.push_back(std::move(field));
        end_offset_map[offset + bit_size].push_back(
            parent->fields.back().get());
      }
    }
  }

  record.RestoreOriginalOrder();
}
