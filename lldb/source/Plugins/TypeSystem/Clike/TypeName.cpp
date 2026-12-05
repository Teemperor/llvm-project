//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TypeName.h"

#include "C/FunctionType.h"
#include "Cpp/Namespace.h"
#include "FunctionScope.h"
#include "RecordType.h"
#include "Type.h"

#include "llvm/Support/Casting.h"

#include <optional>

namespace lldb_private {
using namespace lldb_private::clike;

namespace {

// Append the namespace qualification for `ns` (outermost first), skipping
// inline namespaces so that e.g. `std::__1` prints as `std::`, and anonymous
// namespaces so that a type in one prints unqualified (e.g. `Bar`, matching
// clang, which elides its `(anonymous namespace)` scope).
static void AppendNamespacePrefix(const clike::Namespace *ns,
                                  std::string &out) {
  if (!ns)
    return;
  AppendNamespacePrefix(ns->GetParent(), out);
  if (!ns->IsInline() && !ns->IsAnonymous()) {
    out += ns->GetName().GetName().str();
    out += "::";
  }
}

// Like AppendNamespacePrefix, but for the fully-qualified (non-display) name:
// keeps inline namespaces (e.g. `std::__1::`), matching the raw DWARF
// spelling that data formatters key on.
static void AppendQualifiedNamespacePrefix(const clike::Namespace *ns,
                                           std::string &out) {
  if (!ns)
    return;
  AppendQualifiedNamespacePrefix(ns->GetParent(), out);
  if (!ns->IsAnonymous()) {
    out += ns->GetName().GetName().str();
    out += "::";
  }
}

// Like AppendNamespacePrefix, but for an unnamed tag type (e.g. a lambda). Like
// clang's printer, keep "(anonymous namespace)" here, as it is only elided when
// qualifying named entities.
static void AppendUnnamedTagNamespacePrefix(const clike::Namespace *ns,
                                            std::string &out,
                                            bool keep_inline_namespaces) {
  if (!ns)
    return;
  AppendUnnamedTagNamespacePrefix(ns->GetParent(), out, keep_inline_namespaces);
  if (ns->IsInline() && !keep_inline_namespaces)
    return;
  if (ns->IsAnonymous())
    out += "(anonymous namespace)::";
  else {
    out += ns->GetName().GetName().str();
    out += "::";
  }
}

// The namespace enclosing all scopes that qualify the name of `t` (e.g. `ns`
// for `ns::Outer::Inner`). Null for function-local types, which clang prints
// unqualified.
static const clike::Namespace *GetNameEnclosingNamespace(const Type &t) {
  const DeclarationContext &ctx = t.GetDeclContext();
  if (llvm::isa<FunctionScope>(ctx))
    return nullptr;
  return GetEnclosingNamespace(&ctx);
}

// Append the class and function scopes of `ctx` up to its innermost namespace,
// outermost first, each followed by "::" (e.g. `func()::Local::`), spelled as
// in DWARF qualified names.
static void AppendClassAndFunctionScopes(const DeclarationContext *ctx,
                                         std::string &out) {
  if (!ctx || llvm::isa<Namespace, GlobalScope>(ctx))
    return;
  AppendClassAndFunctionScopes(ctx->GetParent(), out);
  if (const auto *record = llvm::dyn_cast<RecordType>(ctx)) {
    llvm::StringRef name = record->GetUnqualifiedName().GetName();
    if (!name.empty())
      out += name.str();
    else if (record->IsUnion())
      out += "(unnamed union)";
    else if (record->IsClassKeyword())
      out += "(unnamed class)";
    else
      out += "(unnamed struct)";
  } else if (const auto *function = llvm::dyn_cast<FunctionScope>(ctx)) {
    out += function->GetName().GetName().str();
  }
  out += "::";
}

// Count the enclosing namespaces of `ns` (including inline ones), i.e. how many
// leading scope components of a qualified name are namespaces rather than
// enclosing classes.
static unsigned CountNamespaceDepth(const clike::Namespace *ns) {
  unsigned depth = 0;
  for (; ns; ns = ns->GetParent())
    ++depth;
  return depth;
}

// Drop the leading components of `name` for `ns` and its parents (and any
// leading "::"), as the caller emits those itself. Namespace names never
// contain "::". Returns std::nullopt if `name` has fewer components.
static std::optional<llvm::StringRef>
DropNamespaceScopes(llvm::StringRef name, const clike::Namespace *ns) {
  name.consume_front("::");
  for (unsigned ns_depth = CountNamespaceDepth(ns); ns_depth; --ns_depth) {
    size_t sep = name.find("::");
    if (sep == llvm::StringRef::npos)
      return std::nullopt;
    name = name.drop_front(sep + 2);
  }
  return name;
}

// Append the class/function scopes of a nested type (e.g. `Foo<int>::` for
// `Foo<int>::Nested<char>`) verbatim from its DWARF qualified name. The
// namespaces are rendered separately from the Namespace chain.
static void AppendClassScopePrefix(llvm::StringRef qualified_name,
                                   const clike::Namespace *ns,
                                   std::string &out) {
  std::optional<llvm::StringRef> name = DropNamespaceScopes(qualified_name, ns);
  if (!name)
    return;
  // Split off the base name at the last "::" that is not nested in template
  // arguments or a parameter list (e.g. the one in `Tmpl<ns::X>` or
  // `method(ns::X)`). Scanning backwards keeps this robust against scopes
  // that contain operator names such as `operator<`.
  unsigned depth = 0;
  for (size_t i = name->size(); i-- > 1;) {
    char c = (*name)[i];
    if (c == '>' || c == ')')
      ++depth;
    else if ((c == '<' || c == '(') && depth)
      --depth;
    else if (c == ':' && (*name)[i - 1] == ':' && depth == 0) {
      out += name->take_front(i + 1).str();
      return;
    }
  }
}

// Append a pointer/reference declarator `sigil` to the name of the type it
// applies to.
static std::string AppendDeclaratorSigil(std::string name,
                                         llvm::StringRef sigil) {
  // Clang omits the space between a pointer/reference sigil and a following
  // '*' (e.g. "int **", "void **", "int &*"), but keeps it after a plain type
  // name ("int *").
  const bool tight =
      !name.empty() && (name.back() == '*' || name.back() == '&');
  return name + (tight ? "" : " ") + sigil.str();
}

} // namespace

std::string clike::BuildDisplayName(Type *t, bool keep_inline_namespaces) {
  if (!t)
    return "";
  DisplayNameOptions opts;
  opts.keep_inline_namespaces = keep_inline_namespaces;
  return t->GetDisplayName(opts);
}

std::string clike::BuildFunctionName(Type *fn, llvm::StringRef decl,
                                     bool keep_inline_namespaces) {
  return llvm::cast<FunctionType>(fn)->GetDeclaratorName(
      decl, keep_inline_namespaces);
}

std::string clike::BuildCanonicalName(Type *t, bool base_only) {
  if (!t)
    return std::string();
  return t->GetCanonicalName(base_only);
}

std::string clike::BuildScopePrefix(const Type &t,
                                    bool keep_inline_namespaces) {
  std::string result;
  const clike::Namespace *ns = GetNameEnclosingNamespace(t);
  if (keep_inline_namespaces)
    AppendQualifiedNamespacePrefix(ns, result);
  else
    AppendNamespacePrefix(ns, result);
  AppendClassScopePrefix(t.GetName().GetName(), ns, result);
  return result;
}

std::string clike::BuildUnnamedTagScopePrefix(const Type &t,
                                              bool keep_inline_namespaces) {
  std::string result;
  // A type declared directly in a function has no scopes in its name (see
  // GetNameEnclosingNamespace).
  const DeclarationContext &ctx = t.GetDeclContext();
  if (llvm::isa<FunctionScope>(ctx))
    return result;
  AppendUnnamedTagNamespacePrefix(GetNameEnclosingNamespace(t), result,
                                  keep_inline_namespaces);
  AppendClassAndFunctionScopes(&ctx, result);
  return result;
}

std::string clike::Type::GetDisplayName(const DisplayNameOptions &opts) const {
  // A named type (e.g. a typedef), qualified with its enclosing scopes.
  // Builtins carry no unqualified name; fall back to their stored name.
  llvm::StringRef unqualified = GetUnqualifiedName().GetName();
  if (unqualified.empty())
    return GetName().GetName().str();
  return BuildScopePrefix(*this, opts.keep_inline_namespaces) +
         unqualified.str();
}

std::string clike::Type::GetCanonicalName(bool base_only) const {
  // `base_only` asks for the unqualified spelling, like clang's
  // GetTypeNameForDecl(qualified=false), which SymbolFileDWARF::FindTypes
  // matches against. Builtins have no unqualified name. Names come verbatim
  // from the debug info, as formatters match against that spelling.
  if (base_only) {
    llvm::StringRef unqualified = GetUnqualifiedName().GetName();
    if (!unqualified.empty())
      return unqualified.str();
  }
  return GetName().GetName().str();
}

std::string
clike::Type::GetPointeeDisplayName(llvm::StringRef sigil,
                                   const DisplayNameOptions &opts) const {
  // `void *` needs no special case: its pointee is the `void` builtin, whose
  // name is "void".
  return AppendDeclaratorSigil(GetDisplayName(opts), sigil);
}

std::string clike::Type::GetPointeeCanonicalName(llvm::StringRef sigil,
                                                 bool base_only) const {
  return AppendDeclaratorSigil(GetCanonicalName(base_only), sigil);
}

} // namespace lldb_private
