//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGenerator.h"

#include "ClangASTGeneratorInternal.h"
#include "Plugins/ExpressionParser/Clang/ClangModulesDeclVendor.h"
#include "Plugins/ExpressionParser/Clang/ClangPersistentVariables.h"
#include "Plugins/ExpressionParser/Clang/ClangTypeConverter.h"
#include "Plugins/LanguageRuntime/ObjC/ObjCLanguageRuntime.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "lldb/Symbol/CompilerDecl.h"
#include "lldb/Target/Target.h"
#include "lldb/Utility/LLDBLog.h"
#include "lldb/Utility/Log.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/Expr.h"
#include "llvm/ADT/StringSet.h"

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

bool ClangASTGenerator::RedirectObjCInterfaceToRuntimeDefinition(
    TypeSystemClike *&ts, ct::ObjCInterfaceType *&iface) {
  if (!m_target || !iface)
    return false;
  lldb::ProcessSP process_sp = m_target->GetProcessSP();
  if (!process_sp)
    return false;
  ObjCLanguageRuntime *runtime = ObjCLanguageRuntime::Get(*process_sp);
  if (!runtime)
    return false;

  // Build the interface from the ObjC runtime in the scratch TypeSystemClike.
  // The crude runtime types are fine for a throwaway expression AST.
  auto scratch_or = m_target->GetScratchTypeSystemForLanguage(
      lldb::eLanguageTypeObjC_plus_plus);
  if (!scratch_or) {
    llvm::consumeError(scratch_or.takeError());
    return false;
  }
  auto *scratch = llvm::dyn_cast_or_null<TypeSystemClike>(scratch_or->get());
  if (!scratch)
    return false;
  ConstString class_name(iface->GetName());
  if (!class_name)
    return false;
  CompilerType runtime_ct =
      scratch->CreateRuntimeObjCInterface(class_name, *process_sp, *runtime);
  if (!runtime_ct)
    return false;
  auto *runtime_iface = llvm::dyn_cast_or_null<ct::ObjCInterfaceType>(
      TypeSystemClike::GetClikeType(runtime_ct.GetOpaqueQualType()));
  if (!runtime_iface || runtime_iface == iface)
    return false;
  // Only redirect if the runtime has more ivars (e.g. from an extension in
  // another image) or more methods (e.g. NSString's, implemented without debug
  // info); otherwise prefer the better-typed debug info.
  if (runtime_iface->GetNumFields() <= iface->GetNumFields() &&
      runtime_iface->GetNumObjCMethods() <= iface->GetNumObjCMethods())
    return false;

  LLDB_LOG(GetLog(LLDBLog::Expressions),
           "ClangASTGenerator: completing Objective-C interface '{0}' from "
           "the ObjC runtime (ivars/methods hidden from this module's debug "
           "info)",
           iface->GetName());
  ts = scratch;
  iface = runtime_iface;
  return true;
}

clike::ObjCInterfaceType *
ClangASTGenerator::GetModuleObjCInterface(llvm::StringRef class_name,
                                          TypeSystemClike *&ts) {
  if (!m_target || class_name.empty())
    return nullptr;

  auto *persistent = llvm::dyn_cast_or_null<ClangPersistentVariables>(
      m_target->GetPersistentExpressionStateForLanguage(lldb::eLanguageTypeC));
  if (!persistent)
    return nullptr;
  std::shared_ptr<ClangModulesDeclVendor> vendor =
      persistent->GetClangModulesDeclVendor();
  if (!vendor)
    return nullptr;

  std::vector<CompilerDecl> found;
  if (!vendor->FindDecls(ConstString(class_name), /*append=*/false,
                         /*max_matches=*/UINT32_MAX, found))
    return nullptr;

  const clang::ObjCInterfaceDecl *iface_decl = nullptr;
  clang::ASTContext *vendor_ast = nullptr;
  for (const CompilerDecl &cd : found) {
    if (auto *d = llvm::dyn_cast_or_null<clang::ObjCInterfaceDecl>(
            static_cast<clang::Decl *>(cd.GetOpaqueDecl()))) {
      iface_decl = d;
      vendor_ast = &d->getASTContext();
      break;
    }
  }
  if (!iface_decl || !iface_decl->getDefinition())
    return nullptr;

  auto scratch_or = m_target->GetScratchTypeSystemForLanguage(
      lldb::eLanguageTypeObjC_plus_plus);
  if (!scratch_or) {
    llvm::consumeError(scratch_or.takeError());
    return nullptr;
  }
  auto *scratch = llvm::dyn_cast_or_null<TypeSystemClike>(scratch_or->get());
  if (!scratch)
    return nullptr;

  // Translate the module's clang interface (methods with typedef'd signatures,
  // ivars, superclass) into a clike interface owned by the scratch
  // TypeSystemClike.
  ClangTypeConverter converter(*this, *scratch, vendor_ast);
  CompilerType iface_ct =
      converter.ConvertObjCInterface(iface_decl, /*complete=*/true);
  auto *iface = llvm::dyn_cast_or_null<ct::ObjCInterfaceType>(
      TypeSystemClike::GetClikeType(iface_ct.GetOpaqueQualType()));
  if (!iface)
    return nullptr;
  ts = scratch;
  return iface;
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

  // Keep the debug-info interface from before any runtime redirect, as its
  // methods have real typedef'd signatures that runtime type encodings lose.
  ct::ObjCInterfaceType *debug_iface = iface;
  TypeSystemClike *debug_ts = ts;
  debug_ts->CompleteMemberFunctions(*debug_iface);

  // Ivars only visible in another image's debug info (e.g. from a class
  // extension in a shared library) aren't found by DWARF searches, but the ObjC
  // runtime knows the full ivar layout.
  if (RedirectObjCInterfaceToRuntimeDefinition(ts, iface))
    info.clike_iface = iface;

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

  // Add methods as ObjCMethodDecls so message sends type-check. Signatures are
  // merged by full name, preferring imported Clang modules, then debug info
  // (both keep typedefs), then the runtime, whose encodings lose typedefs but
  // which knows all methods.
  llvm::StringSet<> seen_methods;
  TypeSystemClike *module_ts = nullptr;
  if (ct::ObjCInterfaceType *module_iface =
          GetModuleObjCInterface(iface->GetName(), module_ts)) {
    for (uint32_t i = 0; i < module_iface->GetNumObjCMethods(); ++i) {
      const ct::ObjCMethod *method = module_iface->GetObjCMethodAtIndex(i);
      if (seen_methods.insert(method->name.GetName()).second)
        AddObjCMethod(iface_decl, *module_ts, *method);
    }
  }
  if (debug_iface != iface) {
    for (uint32_t i = 0; i < debug_iface->GetNumObjCMethods(); ++i) {
      const ct::ObjCMethod *method = debug_iface->GetObjCMethodAtIndex(i);
      if (seen_methods.insert(method->name.GetName()).second)
        AddObjCMethod(iface_decl, *debug_ts, *method);
    }
  }
  ts->CompleteMemberFunctions(*iface);
  for (uint32_t i = 0; i < iface->GetNumObjCMethods(); ++i) {
    const ct::ObjCMethod *method = iface->GetObjCMethodAtIndex(i);
    if (seen_methods.insert(method->name.GetName()).second)
      AddObjCMethod(iface_decl, *ts, *method);
  }

  // The members were added directly, so no external source is needed to
  // enumerate them.
  iface_decl->setHasExternalLexicalStorage(false);
  iface_decl->setHasExternalVisibleStorage(false);
}

void ClangASTGenerator::AddObjCMethod(clang::ObjCInterfaceDecl *iface_decl,
                                      TypeSystemClike &ts,
                                      const ct::ObjCMethod &method) {
  clang::ASTContext &ast = m_ast;
  llvm::StringRef full_name = method.name.GetName();

  // The full name is `[+-][Class selector-part(s)]`; the selector starts after
  // the first space.
  size_t space = full_name.find(' ');
  if (space == llvm::StringRef::npos)
    return;
  llvm::StringRef selector_str = full_name.substr(space + 1);
  selector_str.consume_back("]");

  // Split the selector into its identifier pieces, counting how many take an
  // argument (`sel:`). A unary selector (`length`) has zero args.
  llvm::SmallVector<const clang::IdentifierInfo *, 8> selector_idents;
  unsigned num_selectors_with_args = 0;
  llvm::StringRef rest = selector_str;
  while (!rest.empty()) {
    size_t colon = rest.find(':');
    if (colon == llvm::StringRef::npos) {
      selector_idents.push_back(&ast.Idents.get(rest));
      break;
    }
    ++num_selectors_with_args;
    selector_idents.push_back(&ast.Idents.get(rest.substr(0, colon)));
    rest = rest.substr(colon + 1);
  }
  if (selector_idents.empty())
    return;

  clang::Selector sel = ast.Selectors.getSelector(
      num_selectors_with_args ? selector_idents.size() : 0,
      selector_idents.data());

  // Build the (self/_cmd-stripped) function prototype for the return type and
  // parameter types.
  clang::QualType fn_qt = GenerateType(ts, method.type.Get());
  const auto *proto =
      fn_qt.isNull() ? nullptr : fn_qt->getAs<clang::FunctionProtoType>();
  if (!proto)
    return;
  if (proto->getNumParams() != num_selectors_with_args)
    return; // Corrupt debug info; give up on this method.

  const bool is_instance = !method.is_class_method;

  // A related-result-type method returns `instancetype`, so a class-method send
  // (`[NSURL URLWithString:...]`) types as the receiver class pointer rather
  // than a bare `id` (whose dereference is unsized). The clike method carries
  // an `id` placeholder return; substitute `instancetype` and mark the decl.
  clang::QualType return_type = method.returns_instancetype
                                    ? ast.getObjCInstanceType()
                                    : proto->getReturnType();

  auto *method_decl =
      clang::ObjCMethodDecl::CreateDeserialized(ast, clang::GlobalDeclID());
  method_decl->setDeclName(sel);
  method_decl->setReturnType(return_type);
  method_decl->setDeclContext(iface_decl);
  method_decl->setInstanceMethod(is_instance);
  method_decl->setVariadic(method.is_variadic);
  method_decl->setPropertyAccessor(false);
  method_decl->setSynthesizedAccessorStub(false);
  method_decl->setImplicit(true);
  method_decl->setDefined(false);
  method_decl->setDeclImplementation(clang::ObjCImplementationControl::None);
  method_decl->setRelatedResultType(method.returns_instancetype);

  const unsigned num_args = proto->getNumParams();
  if (num_args > 0) {
    llvm::SmallVector<clang::ParmVarDecl *, 8> params;
    for (unsigned p = 0; p < num_args; ++p)
      params.push_back(clang::ParmVarDecl::Create(
          ast, method_decl, clang::SourceLocation(), clang::SourceLocation(),
          /*Id=*/nullptr, proto->getParamType(p), /*TInfo=*/nullptr,
          clang::SC_None, /*DefArg=*/nullptr));
    method_decl->setMethodParams(ast, params, {});
  }

  if (method.is_direct) {
    // Mark direct methods `objc_direct` so codegen calls them directly, as they
    // aren't registered with the runtime and objc_msgSend would fail. Without
    // Sema, create the implicit self/_cmd parameters that direct-call codegen
    // reads.
    method_decl->addAttr(
        clang::ObjCDirectAttr::CreateImplicit(ast, clang::SourceLocation()));
    method_decl->createImplicitParams(ast, iface_decl);
  }

  iface_decl->addDecl(method_decl);
}

bool ClangASTGenerator::CompleteObjCInterface(
    clang::ObjCInterfaceDecl *iface_decl) {
  GenerationGuard guard(*this);
  if (m_objc_interfaces.find(iface_decl) == m_objc_interfaces.end())
    return false;
  PopulateObjCInterface(iface_decl);
  return true;
}
