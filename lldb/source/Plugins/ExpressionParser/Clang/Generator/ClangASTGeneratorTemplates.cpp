//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "Plugins/ExpressionParser/Clang/CppModuleHandler.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/Basic/Specifiers.h"

using namespace lldb_private;
namespace ct = clike;

// The set of std templates for which pulling the module definition (with its
// inline member-function bodies) is both useful and safe.
static bool IsSupportedStdModuleTemplate(llvm::StringRef base_name) {
  static constexpr llvm::StringLiteral kSupported[] = {
      // containers
      "array", "deque", "forward_list", "list", "queue", "stack", "vector",
      // pointers
      "shared_ptr", "unique_ptr", "weak_ptr",
      // iterator
      "move_iterator", "__wrap_iter",
      // utility
      "allocator", "pair", "default_delete"};
  for (llvm::StringRef s : kSupported)
    if (base_name == s)
      return true;
  return false;
}

clang::CXXRecordDecl *ClangASTGenerator::TryGetStdModuleSpecialization(
    TypeSystemClike &ts, ct::RecordType &rec, llvm::StringRef qualified_name,
    llvm::StringRef base_name) {
  clang::ASTContext &ast = m_ast;

  // Only meaningful when a C++ module was loaded for this parse (the parser
  // turned on Modules and installed the module's ASTReader as the priority
  // external source -- see SetupImportStdModuleLangOpts / createASTReader).
  if (!ast.getLangOpts().Modules)
    return nullptr;

  // Only std templates we explicitly support, and only names actually in the
  // std namespace (`std::unique_ptr<...>` / `std::__1::unique_ptr<...>`).
  if (!IsSupportedStdModuleTemplate(base_name))
    return nullptr;
  if (!qualified_name.starts_with("std::"))
    return nullptr;

  clang::NamespaceDecl *std_ns = CppModuleHandler::FindImportedNamespace(
      ast.getTranslationUnitDecl(), "std");
  if (!std_ns)
    return nullptr;

  // Look the bare template name up inside std (its primary context so an inline
  // namespace like std::__1 is transparently searched).
  clang::ClassTemplateDecl *class_template = nullptr;
  {
    clang::IdentifierInfo &ii = ast.Idents.get(base_name);
    clang::DeclContext *std_ctx = std_ns->getPrimaryContext();
    for (clang::NamedDecl *d : std_ctx->lookup(clang::DeclarationName(&ii))) {
      if (auto *ctd = llvm::dyn_cast<clang::ClassTemplateDecl>(d)) {
        class_template = ctd;
        break;
      }
    }
  }
  if (!class_template)
    return nullptr;

  // Translate the modeled clike template arguments into clang
  // TemplateArguments, reusing the same conversions as
  // BuildClassTemplateSpecializationDecl. Any argument kind we can't model
  // makes us bail (the caller then synthesizes a debug-info record).
  llvm::SmallVector<clang::TemplateArgument, 4> args;
  for (uint32_t i = 0; i < rec.GetNumTemplateArguments(); ++i) {
    const ct::TemplateArgument *arg = rec.GetTemplateArgumentAtIndex(i);
    if (!arg)
      return nullptr;
    if (arg->kind == lldb::eTemplateArgumentKindType) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt =
          GenerateType(ts, arg->type->Get(), /*build_template_spec=*/true);
      if (arg_qt.isNull())
        return nullptr;
      args.push_back(clang::TemplateArgument(ast.getCanonicalType(arg_qt)));
    } else if (arg->kind == lldb::eTemplateArgumentKindIntegral) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt = GenerateType(ts, arg->type->Get());
      if (arg_qt.isNull() || !arg_qt->isIntegralOrEnumerationType())
        return nullptr;
      llvm::APSInt value =
          arg->integral_value.extOrTrunc(ast.getIntWidth(arg_qt));
      value.setIsSigned(arg_qt->isSignedIntegerOrEnumerationType());
      args.push_back(clang::TemplateArgument(ast, value, arg_qt));
    } else {
      return nullptr;
    }
  }

  // Reuse an existing specialization if the module already has one matching our
  // arguments; otherwise create it against the module's class template so it
  // instantiates from the module's (source-backed) pattern. Mirrors
  // CxxModuleHandler::tryInstantiateStdTemplate.
  llvm::FoldingSetInsertToken insert_pos;
  clang::ClassTemplateSpecializationDecl *result =
      class_template->findSpecialization(args, insert_pos);
  if (result)
    return result;

  result = clang::ClassTemplateSpecializationDecl::Create(
      ast, class_template->getTemplatedDecl()->getTagKind(),
      class_template->getDeclContext(),
      class_template->getTemplatedDecl()->getLocation(),
      class_template->getLocation(), class_template, args,
      /*StrictPackMatch=*/false,
      /*PrevDecl=*/nullptr);
  class_template->AddSpecialization(result, insert_pos);
  if (class_template->isOutOfLine())
    result->setLexicalDeclContext(class_template->getLexicalDeclContext());
  return result;
}

clang::CXXRecordDecl *ClangASTGenerator::BuildClassTemplateSpecializationDecl(
    TypeSystemClike &ts, ct::RecordType &rec, clang::TagTypeKind kind,
    clang::DeclContext *decl_ctx, llvm::StringRef base_name) {
  clang::ASTContext &ast = m_ast;
  if (base_name.empty())
    return nullptr;

  // Build template arguments and parameters from the clike template arguments,
  // like TypeSystemClang's CreateTemplateParameterList. Unsupported argument
  // kinds (e.g. template template arguments) make the caller fall back to a
  // plain record.
  llvm::SmallVector<clang::TemplateArgument, 4> args;
  llvm::SmallVector<clang::NamedDecl *, 4> param_decls;
  clang::DeclContext *tu = ast.getTranslationUnitDecl();
  const unsigned depth = 0;
  for (uint32_t i = 0; i < rec.GetNumTemplateArguments(); ++i) {
    const ct::TemplateArgument *arg = rec.GetTemplateArgumentAtIndex(i);
    if (!arg)
      return nullptr;
    if (arg->kind == lldb::eTemplateArgumentKindType) {
      // Generate type arguments lazily; force-completing them would cascade
      // through the whole template-argument graph.
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt = GenerateType(ts, arg->type->Get());
      if (arg_qt.isNull())
        return nullptr;
      args.push_back(clang::TemplateArgument(arg_qt));
      param_decls.push_back(clang::TemplateTypeParmDecl::Create(
          ast, tu, clang::SourceLocation(), clang::SourceLocation(), depth, i,
          /*Id=*/nullptr, /*Typename=*/false, /*ParameterPack=*/false));
    } else if (arg->kind == lldb::eTemplateArgumentKindIntegral) {
      if (!arg->type)
        return nullptr;
      clang::QualType arg_qt = GenerateType(ts, arg->type->Get());
      if (arg_qt.isNull() || !arg_qt->isIntegralOrEnumerationType())
        return nullptr;
      llvm::APSInt value =
          arg->integral_value.extOrTrunc(ast.getIntWidth(arg_qt));
      value.setIsSigned(arg_qt->isSignedIntegerOrEnumerationType());
      args.push_back(clang::TemplateArgument(ast, value, arg_qt));
      param_decls.push_back(clang::NonTypeTemplateParmDecl::Create(
          ast, tu, clang::SourceLocation(), clang::SourceLocation(), depth, i,
          /*Id=*/nullptr, arg_qt, /*ParameterPack=*/false,
          ast.getTrivialTypeSourceInfo(arg_qt)));
    } else {
      return nullptr;
    }
  }

  clang::IdentifierInfo &ii = ast.Idents.get(base_name);
  clang::DeclarationName decl_name(&ii);

  clang::TemplateParameterList *param_list =
      clang::TemplateParameterList::Create(
          ast, clang::SourceLocation(), clang::SourceLocation(), param_decls,
          clang::SourceLocation(), /*RequiresClause=*/nullptr);

  // The bare template's pattern record (a forward declaration; a class template
  // has "specializations" but the pattern itself is never defined here).
  auto *pattern =
      clang::CXXRecordDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  pattern->setTagKind(kind);
  pattern->setDeclContext(decl_ctx);
  pattern->setDeclName(decl_name);
  for (clang::NamedDecl *param : param_decls)
    param->setDeclContext(pattern);

  auto *class_template =
      clang::ClassTemplateDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  class_template->setDeclContext(decl_ctx);
  class_template->setDeclName(decl_name);
  class_template->setTemplateParameters(param_list);
  class_template->init(pattern);
  pattern->setDescribedClassTemplate(class_template);
  class_template->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, class_template);

  auto *spec = clang::ClassTemplateSpecializationDecl::CreateDeserialized(
      ast, clang::GlobalDeclID());
  spec->setTagKind(kind);
  spec->setDeclContext(decl_ctx);
  spec->setInstantiationOf(class_template);
  spec->setTemplateArgs(clang::TemplateArgumentList::CreateCopy(ast, args));
  llvm::FoldingSetInsertToken insert_pos;
  if (!class_template->findSpecialization(args, insert_pos))
    class_template->AddSpecialization(spec, insert_pos);
  spec->setDeclName(decl_name);
  spec->setStrictPackMatch(false);
  spec->setSpecializationKind(clang::TSK_ExplicitSpecialization);
  spec->setAccess(clang::AS_public);
  AddDeclToContext(decl_ctx, spec);

  // Completed lazily like every other generated record (see PopulateRecord).
  spec->setHasExternalLexicalStorage(true);
  spec->setHasExternalVisibleStorage(true);
  return spec;
}
