//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/C/FunctionType.h"

#include "llvm/ADT/Twine.h"
#include "llvm/Support/ErrorHandling.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char FunctionType::ID = 0;

/// The attribute clang prints after the parameter list of a function type
/// with \p cc.
static llvm::StringRef GetCallingConventionAttribute(CallingConvention cc) {
  switch (cc) {
  case CallingConvention::C:
    return "";
  case CallingConvention::X86StdCall:
    return " __attribute__((stdcall))";
  case CallingConvention::X86FastCall:
    return " __attribute__((fastcall))";
  case CallingConvention::X86ThisCall:
    return " __attribute__((thiscall))";
  case CallingConvention::X86VectorCall:
    return " __attribute__((vectorcall))";
  case CallingConvention::X86Pascal:
    return " __attribute__((pascal))";
  case CallingConvention::X86RegCall:
    return " __attribute__((regcall))";
  case CallingConvention::Win64:
    return " __attribute__((ms_abi))";
  case CallingConvention::X86_64SysV:
    return " __attribute__((sysv_abi))";
  }
  llvm_unreachable("unknown calling convention");
}

std::string
FunctionType::GetDeclaratorName(llvm::StringRef decl,
                                const DisplayNameOptions &opts) const {
  // A function that returns nothing returns the `void` builtin, so there is
  // always a return type to name.
  std::string ret = GetReturnType()->GetDisplayName(opts);
  std::string params;
  for (const TypeRef &param : m_params) {
    if (!params.empty())
      params += ", ";
    params += param.Get().GetDisplayName(opts);
  }
  if (m_is_variadic)
    params += params.empty() ? "..." : ", ...";
  // An empty prototyped parameter list prints as `()` in C++ but `(void)` in C,
  // where `()` means unspecified parameters. Unprototyped functions are
  // modelled as variadic and print as `(...)`.
  else if (params.empty() && m_use_void_for_empty_params)
    params = "void";
  return ret + " " + decl.str() + "(" + params + ")" +
         GetCallingConventionAttribute(m_calling_convention).str();
}

std::string FunctionType::GetDisplayName(const DisplayNameOptions &opts) const {
  return GetDeclaratorName("", opts);
}

// Function types and pointers to them need C declarator syntax
// (`int (*)(const char *)`), which the display name already produces.
std::string FunctionType::GetName() const {
  return GetDisplayName(DisplayNameOptions());
}

std::string
FunctionType::GetPointeeDisplayName(llvm::StringRef sigil,
                                    const DisplayNameOptions &opts) const {
  return GetDeclaratorName(("(" + sigil + ")").str(), opts);
}

std::string FunctionType::GetPointeeName(llvm::StringRef sigil) const {
  return GetPointeeDisplayName(sigil, DisplayNameOptions());
}
