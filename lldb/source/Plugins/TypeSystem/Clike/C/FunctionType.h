//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_FUNCTIONTYPE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_FUNCTIONTYPE_H

#include <cassert>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/ExtensibleRTTI.h"

#include "lldb/lldb-enumerations.h"

#include "Plugins/TypeSystem/Clike/Identifier.h"
#include "Plugins/TypeSystem/Clike/Type.h"

namespace lldb_private {
namespace clike {

/// The calling convention of a function type. \c C is the default convention
/// of the target.
enum class CallingConvention : uint8_t {
  C,
  X86StdCall,
  X86FastCall,
  X86ThisCall,
  X86VectorCall,
  X86Pascal,
  X86RegCall,
  Win64,
  X86_64SysV,
};

/// A function type: a return type plus parameter types. For a member function
/// the parameters exclude the implicit object (`this`) parameter.
class FunctionType : public llvm::RTTIExtends<FunctionType, Type> {
public:
  static char ID;

  /// \p param_names holds the declared name of each parameter in \p params
  /// (an empty Identifier for an unnamed one); it may be shorter than
  /// \p params, in which case the remaining parameters are unnamed.
  /// \p use_void_for_empty_params: see UseVoidForEmptyParams.
  FunctionType(TypeRef return_type, std::vector<TypeRef> params,
               std::vector<Identifier> param_names, bool is_variadic,
               bool use_void_for_empty_params,
               CallingConvention calling_convention = CallingConvention::C)
      : m_return_type(return_type), m_params(std::move(params)),
        m_param_names(std::move(param_names)), m_is_variadic(is_variadic),
        m_use_void_for_empty_params(use_void_for_empty_params),
        m_calling_convention(calling_convention) {
    assert(m_param_names.size() <= m_params.size() &&
           "more parameter names than parameters");
    m_param_names.resize(m_params.size());
  }

  bool IsFunction() const override { return true; }

  /// The declared return type. Never null: a function returning nothing
  /// returns the `void` builtin.
  Type *GetReturnType() const override { return &m_return_type.Get(); }

  uint32_t GetNumParameters() const override { return m_params.size(); }
  Type *GetParameterAtIndex(uint32_t idx) const override {
    if (idx < m_params.size())
      return &m_params[idx].Get();
    return nullptr;
  }

  /// The declared name of the parameter at \p idx (its DW_AT_name), or an empty
  /// StringRef if the parameter was unnamed.
  llvm::StringRef GetParameterNameAtIndex(uint32_t idx) const {
    if (idx < m_param_names.size())
      return m_param_names[idx].GetName();
    return {};
  }

  bool IsVariadic() const { return m_is_variadic; }

  /// Whether an empty, non-variadic parameter list is spelled `(void)`, like
  /// clang's PrintingPolicy::UseVoidForZeroParams. One Context is shared by C
  /// and C++ compile units, so this is decided per function type at parse time
  /// from DW_AT_prototyped and the compile unit's language.
  bool UseVoidForEmptyParams() const { return m_use_void_for_empty_params; }

  CallingConvention GetCallingConvention() const {
    return m_calling_convention;
  }

  lldb::TypeClass GetTypeClass() const override {
    return lldb::eTypeClassFunction;
  }
  uint32_t GetTypeInfo() const override {
    return lldb::eTypeIsFuncPrototype | lldb::eTypeHasValue;
  }

  /// Renders this function signature in C declarator form, placing \p decl
  /// (e.g. "" for a plain function, "(*)" for a function pointer, "(&)" for a
  /// reference) between the return type and the parameter list:
  /// `int (*)(const char *)`.
  std::string GetDeclaratorName(llvm::StringRef decl,
                                const DisplayNameOptions &opts) const;

  std::string GetDisplayName(const DisplayNameOptions &opts) const override;
  std::string GetName() const override;
  std::string
  GetPointeeDisplayName(llvm::StringRef sigil,
                        const DisplayNameOptions &opts) const override;
  std::string GetPointeeName(llvm::StringRef sigil) const override;

private:
  TypeRef m_return_type;
  std::vector<TypeRef> m_params;
  // Parallel to m_params: the declared name of each parameter (empty Identifier
  // for an unnamed parameter). Kept separate so the common size/layout queries
  // that only need parameter *types* don't touch it.
  std::vector<Identifier> m_param_names;
  bool m_is_variadic;
  bool m_use_void_for_empty_params;
  CallingConvention m_calling_convention;
};

} // namespace clike
} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_C_FUNCTIONTYPE_H
