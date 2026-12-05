//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "CStructTypeBuilder.h"

#include "Plugins/TypeSystem/Clang/TypeSystemClang.h"
#include "lldb/Symbol/TypeSystem.h"

#include "llvm/ADT/STLForwardCompat.h"
#include "llvm/Support/Casting.h"

using namespace lldb_private;

CStructTypeBuilder::CStructTypeBuilder(lldb::TypeSystemSP type_system,
                                       llvm::StringRef name, bool is_union)
    : m_type_system(std::move(type_system)) {
  if (auto *clang_ts =
          llvm::dyn_cast_or_null<TypeSystemClang>(m_type_system.get())) {
    clang::TagTypeKind kind =
        is_union ? clang::TagTypeKind::Union : clang::TagTypeKind::Struct;
    m_type = clang_ts->CreateRecordType(
        /*decl_ctx=*/nullptr, OptionalClangModuleID(), name,
        llvm::to_underlying(kind), lldb::eLanguageTypeC);
    if (m_type && !TypeSystemClang::StartTagDeclarationDefinition(m_type))
      m_type = CompilerType();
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
  return CompilerType();
}
