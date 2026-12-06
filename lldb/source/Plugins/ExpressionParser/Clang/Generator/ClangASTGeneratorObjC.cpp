//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/Expr.h"

using namespace lldb_private;
namespace ct = clike;

/// The interface declaration of the Objective-C class type \p qt, if any.
static clang::ObjCInterfaceDecl *GetObjCInterfaceDecl(clang::QualType qt) {
  if (qt.isNull())
    return nullptr;
  const auto *obj_type = qt->getAs<clang::ObjCObjectType>();
  return obj_type ? obj_type->getInterface() : nullptr;
}

clang::QualType
ClangASTGenerator::GenerateObjCInterfaceType(TypeSystemClike &ts,
                                             ct::ObjCInterfaceType &iface,
                                             clang::DeclContext *decl_ctx) {
  clang::ASTContext &ast = m_ast;
  // ObjC classes become ObjCInterfaceDecls so their ivars get the ObjC runtime
  // layout (see PopulateObjCInterface). They start as forward declarations that
  // CompleteObjCInterface completes.
  llvm::StringRef name = unqualifiedName(iface);
  // Unify by name, see m_objc_interfaces_by_name.
  if (!name.empty()) {
    auto by_name = m_objc_interfaces_by_name.find(name);
    if (by_name != m_objc_interfaces_by_name.end()) {
      clang::QualType result = ast.getObjCInterfaceType(by_name->second);
      m_generated[&iface] = result.getAsOpaquePtr();
      // Leave m_reverse pointing at the clike type the decl was first generated
      // for (its ObjCInterfaceInfo drives completion), like the record path.
      return result;
    }
  }
  auto *decl =
      clang::ObjCInterfaceDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  decl->setDeclContext(decl_ctx);
  if (!name.empty())
    decl->setDeclName(&ast.Idents.get(name));
  AddDeclToContext(decl_ctx, decl);
  // Ask clang to call back into us (CompleteType(ObjCInterfaceDecl*)) before
  // it needs the definition.
  decl->setHasExternalLexicalStorage(true);
  decl->setHasExternalVisibleStorage(true);

  clang::QualType result = ast.getObjCInterfaceType(decl);
  auto info = std::make_unique<ObjCInterfaceInfo>();
  info->ts = &ts;
  info->clike_iface = &iface;
  m_objc_interfaces[decl] = std::move(info);
  if (!name.empty())
    m_objc_interfaces_by_name[name] = decl;
  m_generated[&iface] = result.getAsOpaquePtr();
  noteReverse(m_reverse, m_type_owner, ts, result, iface);
  return result;
}

void ClangASTGenerator::PopulateObjCInterface(
    clang::ObjCInterfaceDecl *iface_decl) {
  auto it = m_objc_interfaces.find(iface_decl);
  if (it == m_objc_interfaces.end())
    return;
  ObjCInterfaceInfo &info = *it->second;
  if (info.completed)
    return;
  info.completed = true;

  TypeSystemClike *ts = info.ts;
  ct::ObjCInterfaceType *iface = info.clike_iface;
  clang::ASTContext &ast = m_ast;

  // Make sure the interface's ivars/superclass are parsed from debug info.
  CompilerType clike_ct = ts->GetCompilerType(iface);
  clike_ct.GetCompleteType();

  // Turn the forward declaration into a definition. Clang lays out the ivars
  // itself using the Objective-C runtime ABI (non-fragile), so -- unlike C++
  // records -- we do not supply field offsets via layoutRecordType.
  iface_decl->startDefinition();

  // Superclass (modeled as the interface's single base class).
  if (const ct::BaseClass *super = iface->GetBaseClassAtIndex(0)) {
    clang::QualType super_qt = GenerateType(*ts, super->GetType().Get());
    if (clang::ObjCInterfaceDecl *super_decl = GetObjCInterfaceDecl(super_qt)) {
      CompleteObjCInterface(super_decl);
      iface_decl->setSuperClass(ast.getTrivialTypeSourceInfo(super_qt));
    }
  }

  // Ivars, added as ObjCIvarDecls (not FieldDecls).
  for (uint32_t i = 0; i < iface->GetNumFields(); ++i) {
    const ct::Field *field = iface->GetFieldAtIndex(i);
    clang::QualType ivar_qt = GenerateType(*ts, field->GetType().Get());
    if (ivar_qt.isNull())
      continue;
    EnsureComplete(ivar_qt);

    clang::Expr *bit_width = nullptr;
    if (field->IsBitfield()) {
      llvm::APInt width(ast.getIntWidth(ast.IntTy),
                        field->GetBitfieldBitSize());
      clang::Expr *literal = clang::IntegerLiteral::Create(
          ast, width, ast.IntTy, clang::SourceLocation());
      bit_width = clang::ConstantExpr::Create(
          ast, literal, clang::APValue(llvm::APSInt(width)));
    }

    clang::IdentifierInfo *ident = nullptr;
    if (!field->GetName().GetName().empty())
      ident = &ast.Idents.get(field->GetName().GetName());

    auto *ivar =
        clang::ObjCIvarDecl::CreateDeserialized(ast, clang::GlobalDeclID());
    ivar->setDeclContext(iface_decl);
    ivar->setDeclName(ident);
    ivar->setType(ivar_qt);
    ivar->setAccessControl(clang::ObjCIvarDecl::Public);
    if (bit_width)
      ivar->setBitWidth(bit_width);
    iface_decl->addDecl(ivar);
  }

  // The members were added directly, so no external source is needed to
  // enumerate them.
  iface_decl->setHasExternalLexicalStorage(false);
  iface_decl->setHasExternalVisibleStorage(false);
}

bool ClangASTGenerator::CompleteObjCInterface(
    clang::ObjCInterfaceDecl *iface_decl) {
  GenerationGuard guard(*this);
  if (m_objc_interfaces.find(iface_decl) == m_objc_interfaces.end())
    return false;
  PopulateObjCInterface(iface_decl);
  return true;
}
