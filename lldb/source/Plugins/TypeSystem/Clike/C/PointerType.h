//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_POINTERTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_POINTERTYPE_H

#include <cstdint>
#include <optional>
#include <string>

#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A simple pointer type.
class PointerType : public llvm::RTTIExtends<PointerType, Type> {
public:
  static char ID;

  explicit PointerType(TypeRef pointee_type) : m_pointee_type(pointee_type) {}

  /// The type this pointer points to. E.g., for `int *` this is `int`. Never
  /// null: a `void *` points at the `void` builtin (see TypeRef), so use
  /// BuiltinType::IsVoid to recognize one rather than testing for absence.
  Type *GetPointeeType() const override { return &m_pointee_type.Get(); }

  bool IsPointer() const override { return true; }

  /// True if this is a function-pointer type (`void (*)(int)`), matching
  /// clang's isFunctionPointerType(). A block pointer (`int (^)(int)`) is not
  /// one despite also pointing at a function type, and neither is a *reference*
  /// to a function (`void (&)(int)`) -- which is why this lives on PointerType
  /// rather than being a free function over any pointee. The distinction
  /// matters for formatting: the C++ "function pointer summary" only applies to
  /// pointers, so a function reference must not pick it up.
  bool IsFunctionPointer() const override {
    return !IsBlockPointer() && m_pointee_type.Get().Desugar()->IsFunction();
  }

  // A pointer's size is the target's pointer width, which is a property of the
  // target rather than of the individual pointer, so it isn't stored per
  // pointer: it is recovered from the Context that owns this type (which knows
  // the target triple). Defined out-of-line because it needs Context's
  // definition. See PointerType::GetByteSize in PointerType.cpp.
  std::optional<uint64_t> GetByteSize() const override;

  // A pointer is pointer-aligned, which is its own size -- not the
  // largest-power-of-two-dividing-the-size heuristic Type applies.
  std::optional<uint64_t> GetAlignmentInBits() const override {
    if (std::optional<uint64_t> size = GetByteSize())
      return *size * 8;
    return std::nullopt;
  }

  lldb::Encoding GetEncoding() const override { return lldb::eEncodingUint; }
  lldb::Format GetFormat() const override { return lldb::eFormatHex; }
  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassPointer;
  }
  // Out-of-line because recognizing a pointer to an Objective-C object needs
  // ObjCInterfaceType, which this (C-only) header must not depend on. See
  // PointerType.cpp.
  uint32_t GetTypeInfo() const override;
  Type *GetTransparentChildPointee() override;
  Type *GetNamedMemberPointee() override;

  // A pointer to an Objective-C object is an Objective-C construct, a pointer
  // to a record a C++ one (so class data formatters still fire), and a pointer
  // to anything else (e.g. `int *`, `enum E *`) a C construct. The latter
  // matters for a null pointer: CPlusPlusLanguage::IsNilReference would print
  // a null C++ pointer as "NULL" instead of its address.
  lldb::LanguageType GetMinimumLanguage() const override;

  Type *
  GetDynamicTypeCandidate(DynamicTypeCheck check,
                          llvm::function_ref<void(Type *)> complete) override;

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;
  /// A pointer-typed non-type template argument (e.g. `&temp1.member`) has no
  /// integral value to print; clang falls back to printing the argument's
  /// type name.
  std::string
  GetTemplateArgValueName(uint64_t value,
                          const DisplayNameOptions &opts) const override;

private:
  TypeRef m_pointee_type;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_POINTERTYPE_H
