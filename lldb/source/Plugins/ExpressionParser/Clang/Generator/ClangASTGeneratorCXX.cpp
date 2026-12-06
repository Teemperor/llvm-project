//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"
#include "Plugins/TypeSystem/Clike/C/FunctionType.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/Cpp/Namespace.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/CXXInheritance.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclarationName.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/OperatorKinds.h"
#include "clang/Basic/Specifiers.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

using namespace lldb_private;
namespace ct = clike;
using ct::Desugar;

/// Map the spelling after `operator` (e.g. `==`) to its
/// clang::OverloadedOperatorKind, or OO_None if \p spelling is not an
/// overloadable operator token (e.g. a conversion operator).
static clang::OverloadedOperatorKind
GetOverloadedOperatorKind(llvm::StringRef spelling) {
  return llvm::StringSwitch<clang::OverloadedOperatorKind>(spelling)
      .Case("new", clang::OO_New)
      .Case("delete", clang::OO_Delete)
      .Case("new[]", clang::OO_Array_New)
      .Case("delete[]", clang::OO_Array_Delete)
      .Case("+", clang::OO_Plus)
      .Case("-", clang::OO_Minus)
      .Case("*", clang::OO_Star)
      .Case("/", clang::OO_Slash)
      .Case("%", clang::OO_Percent)
      .Case("^", clang::OO_Caret)
      .Case("&", clang::OO_Amp)
      .Case("|", clang::OO_Pipe)
      .Case("~", clang::OO_Tilde)
      .Case("!", clang::OO_Exclaim)
      .Case("=", clang::OO_Equal)
      .Case("<", clang::OO_Less)
      .Case(">", clang::OO_Greater)
      .Case("+=", clang::OO_PlusEqual)
      .Case("-=", clang::OO_MinusEqual)
      .Case("*=", clang::OO_StarEqual)
      .Case("/=", clang::OO_SlashEqual)
      .Case("%=", clang::OO_PercentEqual)
      .Case("^=", clang::OO_CaretEqual)
      .Case("&=", clang::OO_AmpEqual)
      .Case("|=", clang::OO_PipeEqual)
      .Case("<<", clang::OO_LessLess)
      .Case(">>", clang::OO_GreaterGreater)
      .Case("<<=", clang::OO_LessLessEqual)
      .Case(">>=", clang::OO_GreaterGreaterEqual)
      .Case("==", clang::OO_EqualEqual)
      .Case("!=", clang::OO_ExclaimEqual)
      .Case("<=", clang::OO_LessEqual)
      .Case(">=", clang::OO_GreaterEqual)
      .Case("<=>", clang::OO_Spaceship)
      .Case("&&", clang::OO_AmpAmp)
      .Case("||", clang::OO_PipePipe)
      .Case("++", clang::OO_PlusPlus)
      .Case("--", clang::OO_MinusMinus)
      .Case(",", clang::OO_Comma)
      .Case("->*", clang::OO_ArrowStar)
      .Case("->", clang::OO_Arrow)
      .Case("()", clang::OO_Call)
      .Case("[]", clang::OO_Subscript)
      .Case("co_await", clang::OO_Coawait)
      .Default(clang::OO_None);
}

/// Checks whether \p m1 is an overload of \p m2 (as opposed to an override).
/// Two virtual methods that merely share a name but differ in signature are
/// overloads and need distinct vtable slots; an override shares its base
/// method's slot. Mirrors TypeSystemClang::isOverload.
static bool IsOverload(clang::CXXMethodDecl *m1, clang::CXXMethodDecl *m2) {
  // FIXME: This should detect covariant return types, but currently doesn't
  // (matching TypeSystemClang).
  clang::ASTContext &context = m1->getASTContext();
  const auto *m1Type = llvm::cast<clang::FunctionProtoType>(
      context.getCanonicalType(m1->getType()));
  const auto *m2Type = llvm::cast<clang::FunctionProtoType>(
      context.getCanonicalType(m2->getType()));

  auto compareArgTypes = [&context](const clang::QualType &m1p,
                                    const clang::QualType &m2p) {
    return context.hasSameType(m1p.getUnqualifiedType(),
                               m2p.getUnqualifiedType());
  };

  return (m1->getNumParams() != m2->getNumParams()) ||
         !std::equal(m1Type->param_type_begin(), m1Type->param_type_end(),
                     m2Type->param_type_begin(), compareArgTypes);
}

/// The method of \p base_record that \p decl overrides, if any.
static clang::CXXMethodDecl *
FindOverriddenMethod(clang::CXXMethodDecl *decl,
                     clang::CXXRecordDecl *base_record,
                     clang::CXXBasePath &path) {
  // lookupInBases also visits bases without a definition, and querying their
  // members asserts. Bases a method overrides were already completed by
  // PopulateRecord, so this only skips unrelated bases.
  if (!base_record->hasDefinition())
    return nullptr;

  clang::DeclarationName name = decl->getDeclName();

  // A destructor overrides the base destructor iff the base one is virtual
  // (destructors don't match by name/signature otherwise).
  if (name.getNameKind() == clang::DeclarationName::CXXDestructorName)
    if (clang::CXXDestructorDecl *base_dtor = base_record->getDestructor())
      return base_dtor->isVirtual() ? base_dtor : nullptr;

  // Otherwise, search for the name in the base class.
  for (path.Decls = base_record->lookup(name).begin();
       path.Decls != path.Decls.end(); ++path.Decls) {
    auto *method_decl = llvm::dyn_cast<clang::CXXMethodDecl>(*path.Decls);
    if (method_decl && method_decl->isVirtual() &&
        !IsOverload(decl, method_decl))
      return method_decl;
  }
  return nullptr;
}

/// If \p decl is virtual, record the base methods it overrides. IRGen needs
/// this to reuse the base method's vtable slot; without it virtual calls go
/// through the wrong slot. Mirrors TypeSystemClang::addOverridesForMethod.
void lldb_private::AddOverridesForMethod(clang::CXXMethodDecl *decl) {
  if (!decl->isVirtual())
    return;

  llvm::SmallVector<clang::CXXMethodDecl *, 4> overridden_methods;
  auto find_overridden_methods =
      [&overridden_methods, decl](const clang::CXXBaseSpecifier *specifier,
                                  clang::CXXBasePath &path) {
        auto *base_record = specifier->getType()->getAsCXXRecordDecl();
        if (!base_record)
          return false;
        clang::CXXMethodDecl *overridden =
            FindOverriddenMethod(decl, base_record, path);
        if (!overridden)
          return false;
        overridden_methods.push_back(overridden);
        return true;
      };

  clang::CXXBasePaths paths;
  if (!decl->getParent()->lookupInBases(find_overridden_methods, paths))
    return;
  for (clang::CXXMethodDecl *overridden : overridden_methods)
    decl->addOverriddenMethod(overridden);
}

void ClangASTGenerator::RegisterNamespace(const ct::Namespace &clike_ns,
                                          clang::NamespaceDecl *clang_ns) {
  m_namespaces[&clike_ns] = clang_ns;
}

clang::NamespaceDecl *
ClangASTGenerator::GetRegisteredNamespace(const ct::Namespace &clike_ns) const {
  auto it = m_namespaces.find(&clike_ns);
  return it != m_namespaces.end() ? it->second : nullptr;
}

const ct::Namespace *ClangASTGenerator::GetNamespaceForDecl(
    const clang::NamespaceDecl *clang_ns) const {
  auto it = m_namespace_decls.find(clang_ns);
  return it != m_namespace_decls.end() ? it->second : nullptr;
}

clang::DeclContext *
ClangASTGenerator::GetDeclContextForNamespace(const ct::Namespace *clike_ns) {
  if (!clike_ns)
    return m_ast.getTranslationUnitDecl();

  auto it = m_namespaces.find(clike_ns);
  if (it != m_namespaces.end())
    return clang::Decl::castToDeclContext(it->second);

  // Materialize the enclosing namespace chain, so a namespace-scoped type isn't
  // put in the translation unit where a lookup of `::Foo` would wrongly find
  // it.
  clang::DeclContext *parent =
      GetDeclContextForNamespace(clike_ns->GetParent());
  clang::IdentifierInfo *ident = nullptr;
  if (!clike_ns->IsAnonymous())
    ident = &m_ast.Idents.get(clike_ns->GetName().GetName());

  // Reuse a namespace an imported C++ module already created in `parent` (e.g.
  // `std`). A second NamespaceDecl with the same name makes unqualified
  // references ambiguous.
  if (ident) {
    if (clang::NamespaceDecl *existing =
            CppModuleHandler::FindImportedNamespace(
                parent, clike_ns->GetName().GetName())) {
      clang::Decl::castToDeclContext(existing)->setHasExternalVisibleStorage(
          true);
      RegisterNamespace(*clike_ns, existing);
      m_namespace_decls[existing] = clike_ns;
      return clang::Decl::castToDeclContext(existing);
    }
  }

  auto *nsd = clang::NamespaceDecl::Create(
      m_ast, parent, clike_ns->IsInline(), clang::SourceLocation(),
      clang::SourceLocation(), ident, /*PrevDecl=*/nullptr, /*Nested=*/false);
  // Without external visible storage, qualified lookups like `A::operator<`
  // find nothing, as such members are only resolved lazily through the decl
  // map.
  clang::Decl::castToDeclContext(nsd)->setHasExternalVisibleStorage(true);
  parent->addDecl(nsd);
  RegisterNamespace(*clike_ns, nsd);
  m_namespace_decls[nsd] = clike_ns;
  return clang::Decl::castToDeclContext(nsd);
}

void ClangASTGenerator::AddStaticDataMember(TypeSystemClike &ts,
                                            clang::CXXRecordDecl *decl,
                                            const ct::StaticDataMember &sm) {
  clang::ASTContext &ast = m_ast;
  clang::QualType member_qt = GenerateType(ts, sm.type.Get());
  if (member_qt.isNull())
    return;

  auto *vd = clang::VarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  vd->setDeclContext(decl);
  if (!sm.name.GetName().empty())
    vd->setDeclName(&ast.Idents.get(sm.name.GetName()));
  vd->setType(member_qt);
  vd->setStorageClass(clang::SC_Static);
  vd->setAccess(clang::AS_public);
  if (!sm.mangled_name.GetName().empty())
    vd->addAttr(
        clang::AsmLabelAttr::CreateImplicit(ast, sm.mangled_name.GetName()));

  // For a constant integral member, attach an initializer so `Record::c`
  // folds to a compile-time constant (usable without a running target).
  if (sm.HasConstValue() && member_qt->isIntegralOrEnumerationType()) {
    clang::QualType init_qt = member_qt;
    if (const auto *et = init_qt->getAs<clang::EnumType>())
      init_qt = et->getDecl()->getDefinitionOrSelf()->getIntegerType();
    llvm::APSInt value = sm.const_value->extOrTrunc(ast.getIntWidth(init_qt));
    value.setIsSigned(init_qt->isSignedIntegerOrEnumerationType());
    if (init_qt->isSpecificBuiltinType(clang::BuiltinType::Bool))
      vd->setInit(clang::CXXBoolLiteralExpr::Create(
          ast, !value.isZero(), init_qt.getUnqualifiedType(),
          clang::SourceLocation()));
    else
      vd->setInit(clang::IntegerLiteral::Create(
          ast, value, init_qt.getUnqualifiedType(), clang::SourceLocation()));
    vd->setConstexpr(true);
  }

  decl->addDecl(vd);
}

/// Apply \p mf's cv- and ref-qualifiers, which the clike FunctionType lacks, to
/// \p method_qt. Otherwise qualifier-based overloads collapse into ambiguous
/// identical methods and non-const methods can be called on const objects.
static clang::QualType GetQualifiedMethodType(clang::ASTContext &ast,
                                              clang::QualType method_qt,
                                              const ct::MemberFunction &mf) {
  bool has_ref_qualifier = mf.ref_qualifier != ct::RefQualifier::None;
  if (mf.is_static || !(mf.is_const || mf.is_volatile || has_ref_qualifier))
    return method_qt;
  const auto *proto = method_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return method_qt;
  clang::FunctionProtoType::ExtProtoInfo epi = proto->getExtProtoInfo();
  if (mf.is_const || mf.is_volatile) {
    clang::Qualifiers quals = epi.TypeQuals;
    if (mf.is_const)
      quals.addConst();
    if (mf.is_volatile)
      quals.addVolatile();
    epi.TypeQuals = quals;
  }
  switch (mf.ref_qualifier) {
  case ct::RefQualifier::None:
    break;
  case ct::RefQualifier::LValue:
    epi.RefQualifier = clang::RQ_LValue;
    break;
  case ct::RefQualifier::RValue:
    epi.RefQualifier = clang::RQ_RValue;
    break;
  }
  return ast.getFunctionType(proto->getReturnType(), proto->getParamTypes(),
                             epi);
}

/// The operator the method named \p name declares, or OO_None if it is not an
/// operator. Sets \p is_conversion if it is a conversion operator instead.
static clang::OverloadedOperatorKind ParseOperatorName(llvm::StringRef name,
                                                       bool &is_conversion) {
  is_conversion = false;
  llvm::StringRef rest = name;
  if (!rest.consume_front("operator"))
    return clang::OO_None;
  // clang spells single-token operators without a space
  // (`operator==`), but `new`/`delete` and conversion operators with
  // one (`operator new`, `operator int`).
  llvm::StringRef token = rest.ltrim();
  bool had_space = rest.size() != token.size();
  clang::OverloadedOperatorKind oo = GetOverloadedOperatorKind(token);
  // In DWARF, an explicitly instantiated templated operator has its template
  // arguments right after the token (`operator*<int *, 0>`), so strip them and
  // retry.
  if (oo == clang::OO_None) {
    if (size_t lt = token.find('<'); lt != llvm::StringRef::npos && lt != 0)
      oo = GetOverloadedOperatorKind(token.substr(0, lt));
  }
  // A word-spelled operator (`operator new`, `operator co_await`) is
  // only an operator when spelled with a space; without one it is an
  // ordinary method whose name happens to start with "operator" (e.g.
  // `operatornew`).
  bool token_is_word = !token.empty() && llvm::isAlpha(token.front());
  if (oo != clang::OO_None && token_is_word && !had_space)
    oo = clang::OO_None;
  // A conversion operator: the name after `operator` is a type spelling
  // (`int`, `long`, ...) rather than an operator token.
  if (oo == clang::OO_None && had_space && !token.empty())
    is_conversion = true;
  return oo;
}

/// Create the unattached declaration of the member function \p mf of \p decl.
/// Constructors and destructors need their special declaration names, or clang
/// won't treat e.g. `Foo(2)` as a constructor call.
static clang::CXXMethodDecl *CreateMethodDecl(clang::ASTContext &ast,
                                              clang::CXXRecordDecl *decl,
                                              const ct::MemberFunction &mf,
                                              clang::QualType method_qt) {
  switch (mf.kind) {
  case ct::MemberFunctionKind::Constructor: {
    auto *ctor = clang::CXXConstructorDecl::CreateDeserialized(
        ast, clang::GlobalDeclID(), /*AllocKind=*/0);
    ctor->setDeclName(ast.DeclarationNames.getCXXConstructorName(
        ast.getCanonicalType(ast.getCanonicalTagType(decl))));
    return ctor;
  }
  case ct::MemberFunctionKind::Destructor: {
    auto *dtor = clang::CXXDestructorDecl::CreateDeserialized(
        ast, clang::GlobalDeclID());
    dtor->setDeclName(ast.DeclarationNames.getCXXDestructorName(
        ast.getCanonicalType(ast.getCanonicalTagType(decl))));
    return dtor;
  }
  case ct::MemberFunctionKind::Method: {
    // Operators and conversion operators need their special declaration names
    // (and conversions a CXXConversionDecl) so operator syntax and casts
    // resolve to them. Names merely starting with "operator" (e.g.
    // `operatorint`) stay identifiers.
    bool is_conversion;
    clang::OverloadedOperatorKind oo =
        ParseOperatorName(mf.name.GetName(), is_conversion);

    if (is_conversion) {
      auto *conv = clang::CXXConversionDecl::CreateDeserialized(
          ast, clang::GlobalDeclID());
      const auto *proto = method_qt->getAs<clang::FunctionProtoType>();
      clang::QualType conv_ty =
          proto ? proto->getReturnType() : clang::QualType();
      conv->setDeclName(ast.DeclarationNames.getCXXConversionFunctionName(
          ast.getCanonicalType(conv_ty)));
      return conv;
    }
    auto *method =
        clang::CXXMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    if (oo != clang::OO_None)
      method->setDeclName(ast.DeclarationNames.getCXXOperatorName(oo));
    else
      method->setDeclName(&ast.Idents.get(mf.name.GetName()));
    return method;
  }
  }
  llvm_unreachable("unknown member function kind");
}

void ClangASTGenerator::AddMemberFunction(TypeSystemClike &ts,
                                          clang::CXXRecordDecl *decl,
                                          const ct::MemberFunction &mf) {
  clang::ASTContext &ast = m_ast;
  clang::QualType method_qt = GenerateType(ts, mf.type.Get());
  if (method_qt.isNull())
    return;
  method_qt = GetQualifiedMethodType(ast, method_qt, mf);
  clang::CXXMethodDecl *method = CreateMethodDecl(ast, decl, mf, method_qt);
  method->setDeclContext(decl);
  method->setType(method_qt);
  method->setStorageClass(mf.is_static ? clang::SC_Static : clang::SC_None);
  method->setConstexprKind(clang::ConstexprSpecKind::Unspecified);
  method->setAccess(clang::AS_public);
  method->setVirtualAsWritten(mf.is_virtual);
  // A covariant return type makes clang build a thunk that queries the returned
  // class's layout when laying out the vtable, so complete that record now.
  if (mf.is_virtual) {
    if (const auto *proto = method_qt->getAs<clang::FunctionProtoType>()) {
      clang::QualType ret = proto->getReturnType();
      if (ret->isPointerType() || ret->isReferenceType())
        ret = ret->getPointeeType();
      EnsureComplete(ret);
    }
  }
  if (!mf.asm_label.GetName().empty())
    method->addAttr(
        clang::AsmLabelAttr::CreateImplicit(ast, mf.asm_label.GetName()));
  BuildParams(
      method, method_qt,
      llvm::dyn_cast_or_null<ct::FunctionType>(Desugar(&mf.type.Get())));
  decl->addDecl(method);
}

void ClangASTGenerator::MarkImplicitCopyOpsDeletedByUserMove(
    clang::CXXRecordDecl *decl) {
  // Sema would decide this when the class body closes, but there is no Sema
  // here. Fully replicating Sema::ShouldDeleteSpecialMember needs overload
  // resolution, so only handle the syntactic move rule and leave other cases
  // for Sema to compute lazily.
  if (decl->needsImplicitCopyConstructor() &&
      decl->needsOverloadResolutionForCopyConstructor() &&
      decl->hasUserDeclaredMoveOperation())
    decl->setImplicitCopyConstructorIsDeleted();
  if (decl->needsImplicitCopyAssignment() &&
      decl->needsOverloadResolutionForCopyAssignment() &&
      decl->hasUserDeclaredMoveOperation())
    decl->setImplicitCopyAssignmentIsDeleted();
}

clang::NamedDecl *
ClangASTGenerator::LookupNestedType(const clang::RecordDecl *record_decl,
                                    llvm::StringRef name) {
  GenerationGuard guard(*this);
  auto it = m_records.find(record_decl);
  if (it == m_records.end())
    return nullptr;
  RecordInfo &info = *it->second;

  // Reuse a nested type we already resolved and parented into this record.
  if (auto cached = info.nested_types.find(name);
      cached != info.nested_types.end())
    return cached->second;

  ct::RecordType *rec = info.clike_record;
  TypeSystemClike &ts = *info.ts;
  // Make sure the record's members (including nested types) have been parsed
  // from debug info.
  ts.GetCompilerType(rec).GetCompleteType();

  ct::Type *nested = rec->GetNestedTypeWithName(name);
  if (!nested)
    return nullptr;

  // The nested decl is normally already in this record, but not if it was
  // generated via a same-named record (see m_records_by_name), so re-parent it.
  // Generation only creates a forward declaration, so this can't recurse.
  clang::QualType nested_qt = GenerateType(ts, *nested);
  if (nested_qt.isNull())
    return nullptr;
  clang::NamedDecl *nested_decl = nullptr;
  // Check for a typedef first, as getAs<TagType>() sees through a typedef
  // aliasing a record and the lookup must return the TypedefDecl.
  if (const auto *tdt = nested_qt->getAs<clang::TypedefType>())
    nested_decl = tdt->getDecl();
  else if (const auto *tt = nested_qt->getAs<clang::TagType>())
    nested_decl = tt->getDecl();
  if (!nested_decl)
    return nullptr;

  auto *decl = const_cast<clang::CXXRecordDecl *>(info.clang_decl);
  if (!decl->containsDecl(nested_decl)) {
    if (auto *old_ctx = nested_decl->getLexicalDeclContext();
        old_ctx && old_ctx->containsDecl(nested_decl))
      old_ctx->removeDecl(nested_decl);
    nested_decl->setDeclContext(decl);
    nested_decl->setLexicalDeclContext(decl);
    nested_decl->setAccess(clang::AS_public);
    decl->addDecl(nested_decl);
  }
  info.nested_types[name] = nested_decl;
  return nested_decl;
}
