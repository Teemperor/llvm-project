//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "CStructTypeBuilder.h"

#include "Plugins/TypeSystem/Clang/TypeSystemClang.h"
#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"
#include "lldb/Symbol/TypeSystem.h"

#include "llvm/ADT/STLForwardCompat.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>

using namespace lldb_private;

/// The record \p type of a TypeSystemClike.
static clike::RecordType &GetClikeRecord(const CompilerType &type) {
  return llvm::cast<clike::RecordType>(
      *TypeSystemClike::GetClikeType(type.GetOpaqueQualType()));
}

/// Lock \p ts for building a type in it (see TypeSystemClike's locking note).
static TypeSystemClike::LockSet LockForBuilding(TypeSystemClike &ts) {
  return TypeSystemClike::LockSet(ts.GetLockOrder(), /*exclusive=*/true);
}

CStructTypeBuilder::CStructTypeBuilder(lldb::TypeSystemSP type_system,
                                       llvm::StringRef name, bool is_union)
    : m_type_system(std::move(type_system)), m_is_union(is_union) {
  if (auto *clang_ts =
          llvm::dyn_cast_or_null<TypeSystemClang>(m_type_system.get())) {
    clang::TagTypeKind kind =
        is_union ? clang::TagTypeKind::Union : clang::TagTypeKind::Struct;
    m_type = clang_ts->CreateRecordType(
        /*decl_ctx=*/nullptr, OptionalClangModuleID(), name,
        llvm::to_underlying(kind), lldb::eLanguageTypeC);
    if (m_type && !TypeSystemClang::StartTagDeclarationDefinition(m_type))
      m_type = CompilerType();
  } else if (auto *clike_ts =
                 llvm::dyn_cast_or_null<TypeSystemClike>(m_type_system.get())) {
    TypeSystemClike::LockSet lock = LockForBuilding(*clike_ts);
    clike::Builder builder(*clike_ts);
    // The size is only known once all fields are added (see Finish).
    m_type = builder.CreateRecordType(
        builder.GetGlobalScope(), name, /*byte_size=*/std::nullopt,
        /*is_cpp_class=*/false, is_union, /*is_class_keyword=*/false,
        builder.GetIdentifier(name));
  }
}

CStructTypeBuilder::~CStructTypeBuilder() = default;

void CStructTypeBuilder::AddField(llvm::StringRef name, CompilerType type) {
  assert(!m_finished && "adding a field to a finished struct");
  if (!m_type)
    return;
  // Any failure invalidates the whole struct: a struct with a missing field
  // has the wrong layout.
  if (!type || type.GetTypeSystem().GetSharedPointer() != m_type_system) {
    m_type = CompilerType();
    return;
  }

  if (llvm::isa<TypeSystemClang>(m_type_system.get())) {
    if (!TypeSystemClang::AddFieldToRecordType(m_type, name, type,
                                               /*bitfield_bit_size=*/0))
      m_type = CompilerType();
    return;
  }

  if (auto *clike_ts = llvm::dyn_cast<TypeSystemClike>(m_type_system.get())) {
    // TypeSystemClike takes the offset of each field, so lay out the field
    // like a C compiler would: at the next multiple of its alignment (or at
    // the start of a union). Query the field type before taking the lock, as
    // these queries take it themselves.
    llvm::Expected<uint64_t> size_or_err = type.GetByteSize(nullptr);
    if (!size_or_err) {
      llvm::consumeError(size_or_err.takeError());
      m_type = CompilerType();
      return;
    }
    std::optional<uint64_t> bit_alignment = type.GetTypeBitAlign(nullptr);
    if (!bit_alignment || *bit_alignment == 0 || *bit_alignment % 8) {
      m_type = CompilerType();
      return;
    }
    const uint64_t byte_alignment = *bit_alignment / 8;
    const uint64_t byte_offset =
        m_is_union ? 0 : llvm::alignTo(m_byte_size, byte_alignment);
    m_byte_size = std::max(m_byte_size, byte_offset + *size_or_err);
    m_byte_alignment = std::max(m_byte_alignment, byte_alignment);

    TypeSystemClike::LockSet lock = LockForBuilding(*clike_ts);
    clike::Builder builder(*clike_ts);
    builder.AddField(GetClikeRecord(m_type), builder.GetIdentifier(name),
                     TypeSystemClike::GetClikeType(type.GetOpaqueQualType()),
                     byte_offset);
  }
}

CompilerType CStructTypeBuilder::Finish() {
  assert(!m_finished && "struct was already finished");
  m_finished = true;
  if (!m_type)
    return CompilerType();

  if (llvm::isa<TypeSystemClang>(m_type_system.get())) {
    if (!TypeSystemClang::CompleteTagDeclarationDefinition(m_type))
      return CompilerType();
    return m_type;
  }

  if (auto *clike_ts = llvm::dyn_cast<TypeSystemClike>(m_type_system.get())) {
    TypeSystemClike::LockSet lock = LockForBuilding(*clike_ts);
    clike::Builder builder(*clike_ts);
    clike::RecordType &record = GetClikeRecord(m_type);
    // Pad the record to a multiple of its alignment, so that its fields stay
    // aligned in an array of it.
    builder.SetRecordByteSize(record,
                              llvm::alignTo(m_byte_size, m_byte_alignment));
    builder.SetRecordComplete(record);
    return m_type;
  }
  return CompilerType();
}
