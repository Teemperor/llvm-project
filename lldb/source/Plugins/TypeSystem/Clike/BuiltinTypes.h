//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILTIN_TYPES_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILTIN_TYPES_H

#include "ByteSizedType.h"
#include "LanguageOpts.h"
#include "NamedType.h"
#include "Type.h"

#include <array>
#include <memory>
#include <optional>
#include <vector>

namespace lldb_private {
namespace clike {

class IdentifierMap;

/// Enumerates the builtin types of C, C++ and Objective-C.
enum class BuiltinKind : uint8_t {
  Void,
  Bool,
  Char,
  SignedChar,
  UnsignedChar,
  WCharT,
  Char8,
  Char16,
  Char32,
  Short,
  UnsignedShort,
  Int,
  UnsignedInt,
  Long,
  UnsignedLong,
  LongLong,
  UnsignedLongLong,
  Int128,
  UnsignedInt128,
  Float,
  Double,
  LongDouble,
  NullPtr,
  NumKinds
};

/// Describes a specific builtin type such as 'int'.
class BuiltinType
    : public llvm::RTTIExtends<BuiltinType, NamedType<ByteSizedType<Type>>> {
public:
  static char ID;

  /// \p kind is the canonical builtin kind if this instance is one of the
  /// shared canonical builtin types (see KnownBuiltinTypes). Unknown builtin
  /// types created from raw DWARF attributes have no kind.
  BuiltinType(Identifier name, std::optional<uint64_t> byte_size,
              std::optional<uint64_t> alignment_in_bits,
              lldb::Encoding encoding, lldb::Format format,
              std::optional<BuiltinKind> kind = std::nullopt)
      : RTTIExtends(name, byte_size),
        m_alignment_in_bits(alignment_in_bits.value_or(0)),
        m_encoding(encoding), m_format(format), m_kind(kind) {}

  std::optional<uint64_t> GetAlignmentInBits() const override {
    if (m_alignment_in_bits == 0)
      return std::nullopt;
    return m_alignment_in_bits;
  }

  lldb::Encoding GetEncoding() const override { return m_encoding; }

  /// The builtin kind if this is a known builtin type.
  std::optional<BuiltinKind> GetBuiltinKind() const { return m_kind; }

  /// The display format for values of this type.
  lldb::Format GetFormat() const override { return m_format; }

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassBuiltin;
  }

  uint32_t GetTypeInfo() const override;

  /// The lldb::BasicType this builtin corresponds to, or eBasicTypeInvalid for
  /// a bespoke builtin created from raw DWARF attributes.
  lldb::BasicType GetBasicTypeEnumeration() const override;

  /// True for the narrow character types (char).
  bool IsChar() const override {
    return m_format == lldb::eFormatChar && GetByteSize().value_or(0) == 1;
  }

  /// True for the `void` type.
  bool IsVoid() const override {
    if (m_kind)
      return *m_kind == BuiltinKind::Void;
    // We might have a bespoke 'void' type.
    return m_encoding == lldb::eEncodingInvalid &&
           GetName().GetName() == "void";
  }

  /// True for a builtin the C++ integral promotions apply to ([conv.prom]).
  bool IsPromotableInteger() const override;

  /// Every builtin with an integer encoding.
  bool IsInteger() const override;

  /// The DWARF producer's DW_AT_name suffixes a non-`int` integral template
  /// argument to disambiguate its type (`Foo<1L>`, `Foo<1U>`), which clang's
  /// printer never does (`Foo<1>`) because the type is already known from
  /// context.
  bool HasDivergentTemplateArgSpelling() const override {
    return m_kind != BuiltinKind::Int;
  }

private:
  /// Zero if unknown.
  uint32_t m_alignment_in_bits;
  lldb::Encoding m_encoding = lldb::eEncodingInvalid;
  lldb::Format m_format = lldb::eFormatDefault;
  std::optional<BuiltinKind> m_kind;
};

/// Owns the BuiltinType instances for each BuiltinKind.
class KnownBuiltinTypes {
public:
  KnownBuiltinTypes(const LanguageOpts &opts, IdentifierMap &identifiers);

  /// The canonical instance for a specific builtin kind.
  BuiltinType *Get(BuiltinKind kind) const {
    return m_by_kind[static_cast<size_t>(kind)];
  }

  /// Returns the canonical builtin type matching the given encoding, byte size
  /// and (one of the) known spelling(s).
  BuiltinType *Match(llvm::StringRef name, lldb::Encoding encoding,
                     std::optional<uint64_t> byte_size) const;

  /// Returns the canonical builtin type whose (canonical or alternative)
  /// spelling equals \p name, or nullptr if no enumerated builtin is spelled
  /// that way. Used to answer type lookups by name (e.g. FindTypes).
  BuiltinType *MatchByName(llvm::StringRef name) const;

  /// The alignment in bits of a non-enumerated builtin type with the given
  /// encoding and size: that of the enumerated builtin with the same encoding
  /// and size if any, else that of `_Float16`/`_Float128` or `_BitInt`. Returns
  /// std::nullopt if unknown.
  std::optional<uint64_t>
  GetAlignmentInBits(lldb::Encoding encoding,
                     std::optional<uint64_t> byte_size) const;

  /// The builtin kind corresponding to \p basic_type, or std::nullopt for a
  /// BasicType this type system doesn't model as a builtin (e.g.
  /// eBasicTypeObjCID, which is a typedef over a pointer). The inverse of
  /// BuiltinType::GetBasicTypeEnumeration.
  static std::optional<BuiltinKind>
  KindForBasicType(lldb::BasicType basic_type);

  /// Invoke \p callback for every canonical instance owned here. Used by the
  /// Context that holds them to claim ownership of them (they are created here
  /// rather than through Context::Track, which is what stamps the owner onto
  /// every other type) -- see Type::GetOwningContext.
  template <typename F> void ForEachType(F callback) const {
    for (const std::unique_ptr<BuiltinType> &type : m_storage)
      callback(type.get());
  }

  /// The builtin kind for a \p bit_size wide value of \p encoding, or
  /// std::nullopt if there is none. Backs
  /// TypeSystem::GetBuiltinTypeForEncodingAndBitSize. Where several builtins
  /// share a width, the table in BuiltinTypes.cpp names the preferred one.
  static std::optional<BuiltinKind>
  KindForEncodingAndBitSize(lldb::Encoding encoding, size_t bit_size);

private:
  const LanguageOpts &m_opts;
  // Backing storage for the canonical instances; index has no meaning.
  std::vector<std::unique_ptr<BuiltinType>> m_storage;
  // Canonical instance for each BuiltinKind, indexed by the enum value.
  std::array<BuiltinType *, static_cast<size_t>(BuiltinKind::NumKinds)>
      m_by_kind{};
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_BUILTIN_TYPES_H
