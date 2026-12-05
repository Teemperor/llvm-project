//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"

#include "Plugins/TypeSystem/Clike/Context.h"
#include "Plugins/TypeSystem/Clike/TypeName.h"

#include "llvm/ADT/StringExtras.h"

using namespace lldb_private::clike;

// Storage for the LLVM RTTI discriminator. The address (not the value) is what
// identifies the class, so the initializer is irrelevant.
char ClassType::ID = 0;

std::optional<uint64_t> ClassType::GetAlignmentInBits() const {
  uint64_t min_alignment = 8;
  if (IsPolymorphic())
    min_alignment = GetOwningContext()
                        .GetLanguageOpts()
                        .GetBuiltinAlignments()
                        .pointer_align;
  return ComputeAlignmentInBits(min_alignment);
}

// Render one template argument for the display name. `opts` is passed on to
// nested type arguments so the fully-qualified name keeps defaulted template
// arguments and inline namespaces (e.g. `std::__1::`).
static std::string BuildTemplateArgName(const TemplateArgument &arg,
                                        const DisplayNameOptions &opts) {
  // A type argument always has a type (a `void` argument names the `void`
  // builtin); only a template-template argument, handled next, has none.
  if (arg.kind == lldb::eTemplateArgumentKindType)
    return arg.type->Get().GetDisplayName(opts);
  // A template-template argument (e.g. `T1` in `C<float, T1>`) is kept by name
  // only; print that name.
  if (arg.kind == lldb::eTemplateArgumentKindTemplate)
    return arg.name.GetName().str();
  // Integral (non-type) argument: render according to the argument's type,
  // mirroring clang's TemplateArgument::print.
  if (!arg.type)
    return llvm::toString(arg.integral_value, 10, /*Signed=*/true);
  return arg.type->Get().GetTemplateArgValueName(arg.integral_value, opts);
}

std::string
ClassType::BuildTemplateArgList(const DisplayNameOptions &opts) const {
  std::string args;
  for (const TemplateArgument &arg : m_template_args) {
    if (opts.hide_default_args && arg.is_default)
      continue;
    if (!args.empty())
      args += ", ";
    args += BuildTemplateArgName(arg, opts);
  }
  // No (non-default) arguments, e.g. a specialization over an empty pack. Clang
  // still prints an empty argument list: `TypePack<>`.
  if (args.empty())
    return "<>";
  // Match clang's default printing policy (SplitTemplateClosers): put a space
  // between two consecutive closing angle brackets so a nested instantiation
  // prints as `Foo<Foo<int> >`, not `Foo<Foo<int>>`.
  std::string closer = args.back() == '>' ? " >" : ">";
  return "<" + args + closer;
}

std::string ClassType::GetDisplayName(const DisplayNameOptions &opts) const {
  // Reconstruct "base<non-default args>" for a template instantiation, even one
  // over an empty pack (`TypePack<>`). Otherwise use the unqualified spelling,
  // which also covers incomplete templates whose args aren't parsed yet.
  llvm::StringRef unqualified = GetUnqualifiedName().GetName();
  if (!IsTemplateInstantiation() || IsUnnamed())
    return RecordType::GetDisplayName(opts);
  return BuildScopePrefix(*this, opts.keep_inline_namespaces) +
         unqualified.substr(0, unqualified.find('<')).str() +
         BuildTemplateArgList(opts);
}

std::string ClassType::GetName() const {
  if (!NeedsTemplateNameReconstruction())
    return RecordType::GetName();
  // Fully-qualified: prefix the enclosing namespace/class scopes, keeping
  // inline namespaces (unlike the display name) as in the DWARF spelling.
  return BuildScopePrefix(*this, /*keep_inline_namespaces=*/true) +
         GetBaseName();
}

std::string ClassType::GetBaseName() const {
  // The name normally comes verbatim from the debug info and is only rebuilt
  // from the template arguments when the DWARF spelling diverges from clang's.
  // Unlike the display name, this keeps defaulted arguments.
  if (!NeedsTemplateNameReconstruction())
    return RecordType::GetBaseName();
  llvm::StringRef unqualified = GetUnqualifiedName().GetName();
  DisplayNameOptions opts;
  opts.hide_default_args = false;
  opts.keep_inline_namespaces = true;
  return unqualified.substr(0, unqualified.find('<')).str() +
         BuildTemplateArgList(opts);
}

// Rebuild when an argument's DWARF spelling diverges from clang's
// TemplateArgument::print (see Type::HasDivergentTemplateArgSpelling), or when
// a type argument's own name needs rebuilding (`Foo<Bar<1L>>`).
bool ClassType::NeedsTemplateNameReconstruction() const {
  if (!IsTemplateInstantiation())
    return false;
  for (const TemplateArgument &arg : m_template_args) {
    if (arg.kind == lldb::eTemplateArgumentKindType) {
      if (arg.type->Get().NeedsTemplateNameReconstruction())
        return true;
      continue;
    }
    if (arg.kind != lldb::eTemplateArgumentKindIntegral)
      continue;
    if (arg.type && arg.type->Get().HasDivergentTemplateArgSpelling())
      return true;
  }
  return false;
}
