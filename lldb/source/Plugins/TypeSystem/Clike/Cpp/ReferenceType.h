//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_REFERENCETYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_REFERENCETYPE_H

#include <cassert>
#include <cstdint>
#include <optional>
#include <string>

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// A C++ reference type: lvalue `T &` or rvalue `T &&`. At runtime a reference
/// is represented by an address (like a pointer), but it is transparent when
/// exploring its value: its single child is the referenced object.
class ReferenceType : public llvm::RTTIExtends<ReferenceType, Type> {
public:
  static char ID;

  /// \p byte_size is the size of the address representing the reference
  /// (the target's pointer width).
  ReferenceType(TypeRef pointee_type, bool is_rvalue,
                std::optional<uint64_t> byte_size)
      : m_pointee_type(pointee_type), m_byte_size(ToStoredSize(byte_size)),
        m_is_rvalue(is_rvalue) {}

  /// The type this reference refers to. E.g., for `int &` this is `int`.
  Type *GetPointeeType() const override { return &m_pointee_type.Get(); }

  /// True for an rvalue reference (`T &&`), false for an lvalue one (`T &`).
  bool IsRValue() const { return m_is_rvalue; }

  bool IsReference() const override { return true; }
  bool IsRValueReference() const override { return m_is_rvalue; }

  // A reference only appears in C++, but what it refers to determines the
  // language: `Shape &` must report C++ (so e.g. GetVTable's language-runtime
  // lookup and class formatters fire) exactly like `Shape` does, matching
  // TypeSystemClang's GetCanonicalQualType(type).getNonReferenceType().
  lldb::LanguageType GetMinimumLanguage() const override {
    return m_pointee_type.Get().Desugar()->GetMinimumLanguage();
  }

  // A reference to a polymorphic class is a possible dynamic type. (A
  // reference can't be to void, and an Objective-C object is only ever
  // reached through a pointer.)
  Type *
  GetDynamicTypeCandidate(DynamicTypeCheck check,
                          llvm::function_ref<void(Type *)> complete) override {
    Type *pointee = m_pointee_type.Get().Desugar();
    if ((check & DynamicTypeCheck::CPlusPlus) != DynamicTypeCheck::None &&
        pointee->IsDynamicClass(complete))
      return pointee;
    return nullptr;
  }

  // A reference is transparent: its children are those of the referenced type.
  // Like a pointer, this must not force completion of the referent.
  Type *GetTransparentChildPointee() override {
    Type *pointee = &m_pointee_type.Get();
    if (pointee->IsAggregate() && pointee->IsComplete())
      return pointee;
    return nullptr;
  }
  Type *GetNamedMemberPointee() override {
    Type *pointee = &m_pointee_type.Get();
    return pointee->IsAggregate() ? pointee : nullptr;
  }

  // A reference is represented by an address, so it has the (small) target
  // pointer width. Stored compactly like PointerType's size (see there).
  std::optional<uint64_t> GetByteSize() const override {
    return m_byte_size == 0 ? std::nullopt
                            : std::optional<uint64_t>(m_byte_size);
  }

  // Like a pointer, a reference is pointer-aligned (see
  // PointerType::GetAlignmentInBits).
  std::optional<uint64_t> GetAlignmentInBits() const override {
    if (std::optional<uint64_t> size = GetByteSize())
      return *size * 8;
    return std::nullopt;
  }

  lldb::Encoding GetEncoding() const override { return lldb::eEncodingUint; }
  lldb::Format GetFormat() const override { return lldb::eFormatHex; }
  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassReference;
  }
  uint32_t GetTypeInfo() const override {
    return lldb::eTypeHasChildren | lldb::eTypeIsReference |
           lldb::eTypeHasValue;
  }

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetCanonicalName(bool base_only) const override;
  /// Like PointerType::GetTemplateArgValueName.
  std::string
  GetTemplateArgValueName(uint64_t value,
                          const DisplayNameOptions &opts) const override {
    return GetDisplayName(opts);
  }

private:
  static uint8_t ToStoredSize(std::optional<uint64_t> byte_size) {
    assert(byte_size.value_or(0) <= UINT8_MAX && "reference size out of range");
    return static_cast<uint8_t>(byte_size.value_or(0));
  }

  TypeRef m_pointee_type;
  uint8_t m_byte_size = 0;
  bool m_is_rvalue = false;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_CPP_REFERENCETYPE_H
