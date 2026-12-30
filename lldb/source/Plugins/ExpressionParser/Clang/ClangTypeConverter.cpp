//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangTypeConverter.h"

#include "Generator/ClangASTGenerator.h"

#include "Plugins/TypeSystem/Clike/Builder.h"
#include "Plugins/TypeSystem/Clike/Cpp/ClassType.h"
#include "Plugins/TypeSystem/Clike/ObjC/Interface.h"
#include "Plugins/TypeSystem/Clike/RecordType.h"
#include "Plugins/TypeSystem/Clike/Type.h"
#include "Plugins/TypeSystem/Clike/TypeSystemClike.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/RecordLayout.h"

using namespace lldb_private;
using namespace lldb;
namespace ct = clike;

ClangTypeConverter::ClangTypeConverter(ClangASTGenerator &generator,
                                       TypeSystemClike &target,
                                       clang::ASTContext *source_ast)
    : m_generator(generator), m_target(target),
      m_ast(source_ast ? *source_ast : generator.m_ast) {}

CompilerType ClangTypeConverter::Convert(clang::QualType qt) {
  if (qt.isNull())
    return {};

  // We never generate AutoType/DeducedType nodes, so they aren't in the reverse
  // map. Peel to the deduced type, which becomes the result type.
  qt = Desugar(qt);
  if (qt.isNull())
    return {};

  // typeof/decltype sugar isn't in the reverse map either. Map the underlying
  // type and wrap it in display sugar that keeps the source spelling, like
  // TypeSystemClang does for `decltype(i) j`.
  if (llvm::isa<clang::TypeOfExprType, clang::TypeOfType, clang::DecltypeType>(
          qt.getTypePtr()))
    return ConvertTypeOf(qt);

  // Types we generated (including cv-qualified variants) map back directly.
  bool found = false;
  if (CompilerType mapped = ConvertViaReverseMap(qt, found); found)
    return mapped;

  // Preserve cv-qualifiers the parser applied itself by mapping the unqualified
  // type and re-wrapping it. Must run before the getAs<T>() checks below, which
  // desugar through and drop local qualifiers.
  if (qt.hasLocalQualifiers()) {
    if (CompilerType inner = Convert(qt.getLocalUnqualifiedType()))
      return clike::Builder(m_target).CreateCVQualifiedType(
          inner, qt.isLocalConstQualified(), qt.isLocalVolatileQualified());
    return {};
  }

  // A typedef the parser defined itself (e.g. `typedef int $bar`) isn't in the
  // reverse map, so rebuild it. Must come before ConvertBuiltin/ConvertRecord,
  // as getAs<T>() looks through typedef sugar and would drop the typedef.
  if (const auto *tdt = qt->getAs<clang::TypedefType>())
    return ConvertTypedef(tdt);

  // Builtin types (int, unsigned long, bool, ...) the parser created on its own
  // -- e.g. the result type of `1 + 1`, a `sizeof` expression, or a cast -- are
  // never in the reverse map because we didn't generate them. Map them onto the
  // corresponding TypeSystemClike builtin so the result type can be sized.
  if (const auto *bt = qt->getAs<clang::BuiltinType>()) {
    if (CompilerType builtin = ConvertBuiltin(bt))
      return builtin;
  }

  // A record type the parser defined itself (e.g. a `struct Test { ... };`
  // written directly in the expression source) has no clike counterpart and so
  // isn't in the reverse map. Rebuild an equivalent clike record.
  if (const auto *rt = qt->getAs<clang::RecordType>())
    return ConvertRecord(rt);

  // A bare Objective-C interface type (`NSString`, the pointee of an
  // `NSString *` a module method's signature refers to) has no clike
  // counterpart when it comes from a foreign ASTContext (a Clang module).
  // Transport it as a forward interface; the class it's used through only needs
  // its name here.
  if (const auto *obj = qt->getAs<clang::ObjCObjectType>())
    if (const clang::ObjCInterfaceDecl *iface_decl = obj->getInterface())
      return ConvertObjCInterface(iface_decl, /*complete=*/false);

  // Simple derived types (a reference or pointer created by the parser itself,
  // e.g. the `T &` VarDecls we synthesize for locals or the result
  // synthesizer's pointer wrappers) aren't in the map. Reconstruct them.
  return ConvertDerived(qt);
}

CompilerType ClangTypeConverter::ConvertTypeOf(clang::QualType qt) {
  CompilerType inner = Convert(qt.getCanonicalType());
  if (!inner)
    return {};
  std::string spelling = qt.getAsString(m_ast.getPrintingPolicy());
  if (spelling.empty())
    return inner;
  return clike::Builder(m_target).CreateElaboratedType(spelling, inner);
}

clang::QualType ClangTypeConverter::Desugar(clang::QualType qt) {
  const auto *deduced = qt->getAs<clang::DeducedType>();
  if (!deduced)
    return qt;
  if (deduced->getDeducedType().isNull())
    return {};
  return m_ast.getQualifiedType(deduced->getDeducedType(),
                                qt.getLocalQualifiers());
}

CompilerType ClangTypeConverter::ConvertViaReverseMap(clang::QualType qt,
                                                      bool &found) {
  found = false;
  auto direct = m_generator.m_reverse.find(qt.getAsOpaquePtr());
  auto find = direct;
  // A typedef named through a qualifier (e.g. `GlobalTypedef::V`) isn't the
  // bare TypedefType we registered. Rebuild the bare (uniqued) typedef from the
  // decl and look that up instead of losing it to the canonical fallback.
  if (find == m_generator.m_reverse.end()) {
    if (const auto *tdt = qt->getAs<clang::TypedefType>()) {
      clang::QualType bare =
          m_ast.getTypedefType(clang::ElaboratedTypeKeyword::None,
                               /*Qualifier=*/std::nullopt, tdt->getDecl());
      find = m_generator.m_reverse.find(bare.getAsOpaquePtr());
      // An unregistered bare typedef was defined by the parser. The canonical
      // fallback would return an unrelated type with the same canonical type,
      // so let ConvertTypedef rebuild it instead.
      if (find == m_generator.m_reverse.end())
        return {};
    }
  }
  if (find == m_generator.m_reverse.end())
    find = m_generator.m_reverse.find(qt.getCanonicalType().getAsOpaquePtr());
  if (find == m_generator.m_reverse.end())
    return {};

  found = true;

  // A record forward-declared in its own module but completed from another
  // module's definition maps to that complete definition so it can be sized.
  if (auto redirect = m_generator.m_cross_module_complete.find(find->second);
      redirect != m_generator.m_cross_module_complete.end())
    return redirect->second;

  // Hand the type back in the TypeSystemClike that owns it, not m_target. Its
  // completion state (forward-decl-to-DIE map, SymbolFile) lives there; the
  // scratch TypeSystemClike has no SymbolFile, so the type would become
  // uncompletable. This doesn't force completion by itself.
  TypeSystemClike *owner = m_generator.m_type_owner.lookup(find->second);
  CompilerType mapped =
      (owner ? *owner : m_target).GetCompilerType(find->second);

  // The parser kept spelling sugar (e.g. `::Struct`) that only resolved via the
  // canonical fallback. Preserve it as display sugar like TypeSystemClang, so
  // the canonical name stays `Struct` for name-based formatters.
  if (mapped && direct == m_generator.m_reverse.end() &&
      qt.getAsOpaquePtr() != qt.getCanonicalType().getAsOpaquePtr()) {
    std::string spelling = qt.getAsString(m_ast.getPrintingPolicy());
    if (!spelling.empty()) {
      return clike::Builder(m_target).CreateElaboratedType(spelling, mapped);
    }
  }
  return mapped;
}

CompilerType ClangTypeConverter::ConvertBuiltin(const clang::BuiltinType *bt) {
  lldb::BasicType basic = lldb::eBasicTypeInvalid;
  switch (bt->getKind()) {
  case clang::BuiltinType::Void:
    basic = lldb::eBasicTypeVoid;
    break;
  case clang::BuiltinType::Bool:
    basic = lldb::eBasicTypeBool;
    break;
  case clang::BuiltinType::Char_U:
  case clang::BuiltinType::Char_S:
    basic = lldb::eBasicTypeChar;
    break;
  case clang::BuiltinType::UChar:
    basic = lldb::eBasicTypeUnsignedChar;
    break;
  case clang::BuiltinType::SChar:
    basic = lldb::eBasicTypeSignedChar;
    break;
  case clang::BuiltinType::WChar_U:
  case clang::BuiltinType::WChar_S:
    basic = lldb::eBasicTypeWChar;
    break;
  case clang::BuiltinType::Char8:
    basic = lldb::eBasicTypeChar8;
    break;
  case clang::BuiltinType::Char16:
    basic = lldb::eBasicTypeChar16;
    break;
  case clang::BuiltinType::Char32:
    basic = lldb::eBasicTypeChar32;
    break;
  case clang::BuiltinType::Short:
    basic = lldb::eBasicTypeShort;
    break;
  case clang::BuiltinType::UShort:
    basic = lldb::eBasicTypeUnsignedShort;
    break;
  case clang::BuiltinType::Int:
    basic = lldb::eBasicTypeInt;
    break;
  case clang::BuiltinType::UInt:
    basic = lldb::eBasicTypeUnsignedInt;
    break;
  case clang::BuiltinType::Long:
    basic = lldb::eBasicTypeLong;
    break;
  case clang::BuiltinType::ULong:
    basic = lldb::eBasicTypeUnsignedLong;
    break;
  case clang::BuiltinType::LongLong:
    basic = lldb::eBasicTypeLongLong;
    break;
  case clang::BuiltinType::ULongLong:
    basic = lldb::eBasicTypeUnsignedLongLong;
    break;
  case clang::BuiltinType::Int128:
    basic = lldb::eBasicTypeInt128;
    break;
  case clang::BuiltinType::UInt128:
    basic = lldb::eBasicTypeUnsignedInt128;
    break;
  case clang::BuiltinType::Float:
    basic = lldb::eBasicTypeFloat;
    break;
  case clang::BuiltinType::Double:
    basic = lldb::eBasicTypeDouble;
    break;
  case clang::BuiltinType::LongDouble:
    basic = lldb::eBasicTypeLongDouble;
    break;
  default:
    break;
  }
  if (basic != lldb::eBasicTypeInvalid)
    return m_target.GetBasicTypeFromAST(basic);
  return {};
}

/// Build the Namespace chain enclosing \p decl_ctx, skipping non-namespace
/// contexts such as linkage-specs, and return the innermost one (or the global
/// scope). Without it, parser-resolved types such as `std::size_t` would print
/// unqualified.
static const clike::DeclarationContext &
BuildDeclNamespace(const clang::DeclContext *decl_ctx,
                   clike::Builder &builder) {
  llvm::SmallVector<const clang::NamespaceDecl *, 4> namespaces;
  for (const clang::DeclContext *ctx = decl_ctx; ctx; ctx = ctx->getParent())
    if (const auto *nsd = llvm::dyn_cast<clang::NamespaceDecl>(ctx))
      namespaces.push_back(nsd);
  const clike::Namespace *ns = nullptr;
  for (const clang::NamespaceDecl *nsd : llvm::reverse(namespaces))
    ns = &builder.GetNamespace(nsd->getName(), ns, nsd->isInline());
  if (ns)
    return *ns;
  return builder.GetGlobalScope();
}

CompilerType ClangTypeConverter::ConvertRecord(const clang::RecordType *rt) {
  clang::RecordDecl *decl = rt->getDecl();
  clang::RecordDecl *rd = decl->getDefinition();
  if (rd && rd->isCompleteDefinition()) {
    clang::QualType qt(rt, 0);
    const clang::ASTRecordLayout &layout = m_ast.getASTRecordLayout(rd);
    std::string name = rd->getNameAsString();
    clike::Builder builder(m_target);
    CompilerType record = builder.CreateRecordType(
        BuildDeclNamespace(rd->getDeclContext(), builder), name,
        m_ast.getTypeSizeInChars(qt).getQuantity(),
        /*is_cpp_class=*/llvm::isa<clang::CXXRecordDecl>(rd),
        /*is_union=*/rd->isUnion(), /*is_class_keyword=*/false);
    auto *clike_record = llvm::cast<ct::RecordType>(
        static_cast<ct::Type *>(record.GetOpaqueQualType()));
    // Base classes (C++ only). The layout is complete here, so use its concrete
    // base offsets (unlike DWARF, where virtual bases have none). Emit direct
    // bases in declaration order to match TypeSystemClang.
    auto *clike_class = llvm::dyn_cast<ct::ClassType>(clike_record);
    if (const auto *cxx = llvm::dyn_cast<clang::CXXRecordDecl>(rd);
        cxx && clike_class) {
      for (const clang::CXXBaseSpecifier &base : cxx->bases()) {
        const auto *base_rd = base.getType()->getAsCXXRecordDecl();
        if (!base_rd)
          continue;
        CompilerType base_type = Convert(base.getType());
        if (!base_type)
          return {};
        const bool is_virtual = base.isVirtual();
        clang::CharUnits off = is_virtual ? layout.getVBaseClassOffset(base_rd)
                                          : layout.getBaseClassOffset(base_rd);
        builder.AddBaseClass(
            *clike_class,
            *static_cast<ct::Type *>(base_type.GetOpaqueQualType()),
            off.getQuantity(), is_virtual);
      }
    }
    unsigned field_idx = 0;
    for (const clang::FieldDecl *fd : rd->fields()) {
      CompilerType field_type = Convert(fd->getType());
      if (!field_type)
        return {};
      uint64_t bit_offset = layout.getFieldOffset(field_idx++);
      builder.AddField(*clike_record,
                       builder.GetIdentifier(fd->getNameAsString()),
                       static_cast<ct::Type *>(field_type.GetOpaqueQualType()),
                       bit_offset / 8);
    }
    builder.SetRecordComplete(*clike_record);
    return record;
  }
  // A record the parser only forward-declared (e.g. `struct S;` used as `S *`).
  // Rebuild it as an incomplete record so the pointer can be built.
  std::string name = decl->getNameAsString();
  clike::Builder builder(m_target);
  return builder.CreateRecordType(
      BuildDeclNamespace(decl->getDeclContext(), builder), name,
      /*byte_size=*/std::nullopt,
      /*is_cpp_class=*/llvm::isa<clang::CXXRecordDecl>(decl),
      /*is_union=*/decl->isUnion(), /*is_class_keyword=*/false);
}

CompilerType ClangTypeConverter::ConvertTypedef(const clang::TypedefType *tdt) {
  clang::TypedefNameDecl *decl = tdt->getDecl();
  CompilerType underlying = Convert(decl->getUnderlyingType());
  if (!underlying)
    return {};
  clike::Builder builder(m_target);
  // A member typedef (e.g. `std::shared_ptr<Foo>::element_type`) has a record
  // context, which this converter doesn't model. Use the global scope so it
  // prints unqualified like in TypeSystemClang, not as `std::element_type`.
  const clike::DeclarationContext &decl_context =
      decl->getDeclContext()->isRecord()
          ? builder.GetGlobalScope()
          : BuildDeclNamespace(decl->getDeclContext(), builder);
  return builder.CreateTypedefType(decl_context, decl->getName(), underlying);
}

CompilerType ClangTypeConverter::ConvertObjCObjectPointer(
    const clang::ObjCObjectPointerType *objc_ptr) {
  // The `id`/`Class` pseudo-types have no backing interface and aren't in the
  // reverse map. Rebuild them as pointers to the opaque `objc_object`/
  // `objc_class` record, matching how TypeSystemClike models `id`.
  if (objc_ptr->isObjCIdType() || objc_ptr->isObjCClassType()) {
    clike::Builder builder(m_target);
    const bool is_class = objc_ptr->isObjCClassType();
    CompilerType opaque = builder.CreateRecordType(
        builder.GetGlobalScope(), is_class ? "objc_class" : "objc_object",
        /*byte_size=*/std::nullopt, /*is_cpp_class=*/false,
        /*is_union=*/false);
    CompilerType ptr = builder.CreatePointerType(opaque);
    // `id` / `Class` are typedefs over `objc_object *` / `objc_class *`;
    // preserve that spelling so an expression result prints as `(id)` /
    // `(Class)` rather than the underlying `objc_object *` (matching how the
    // DWARF parser models `id` and TypeSystemClang's result type).
    return builder.CreateTypedefType(builder.GetGlobalScope(),
                                     is_class ? "Class" : "id", ptr);
  }
  // A pointer to an Objective-C class (`Foo *`) the parser formed. Map the
  // pointee interface and wrap it in a clike pointer.
  if (CompilerType pointee = Convert(objc_ptr->getPointeeType()))
    return clike::Builder(m_target).CreatePointerType(pointee);
  return {};
}

CompilerType ClangTypeConverter::ConvertDerived(clang::QualType qt) {
  if (const auto *objc_ptr = qt->getAs<clang::ObjCObjectPointerType>())
    return ConvertObjCObjectPointer(objc_ptr);
  if (qt->isReferenceType()) {
    if (CompilerType pointee = Convert(qt->getPointeeType()))
      return clike::Builder(m_target).CreateReferenceType(
          pointee, qt->isRValueReferenceType());
  } else if (qt->isPointerType()) {
    if (CompilerType pointee = Convert(qt->getPointeeType()))
      return clike::Builder(m_target).CreatePointerType(pointee);
  } else if (const auto *bpt = qt->getAs<clang::BlockPointerType>()) {
    // A block-literal expression (`^int(int){...}`) has a block-pointer type
    // (`int (^)(int)`). Rebuild it as a block pointer over its (function)
    // pointee so the result can be sized and stored.
    if (CompilerType pointee = Convert(bpt->getPointeeType()))
      return clike::Builder(m_target).CreateBlockPointerType(pointee);
  } else if (const auto *cx = qt->getAs<clang::ComplexType>()) {
    // A complex value produced by the expression (e.g. `a + (1.0f + 2.0fi)`)
    // maps back to a TypeSystemClike ComplexType over its mapped element.
    if (CompilerType element = Convert(cx->getElementType()))
      return clike::Builder(m_target).CreateComplexType(element);
  } else if (const auto *fpt = qt->getAs<clang::FunctionProtoType>()) {
    // A function type the parser formed (e.g. the pointee of a function-pointer
    // cast result). Rebuild it so a pointer to it can be sized/stored.
    return ConvertFunctionProto(fpt);
  } else if (const clang::VectorType *vt = qt->getAs<clang::VectorType>()) {
    // A vector type (e.g. an ext_vector `float
    // __attribute__((ext_vector_type(4)))` or a vector-format reinterpretation
    // result). Rebuild it as a clike vector array so it can be sized and
    // formatted as a vector.
    if (CompilerType element = Convert(vt->getElementType())) {
      return clike::Builder(m_target).CreateArrayType(
          element, vt->getNumElements(), /*is_vector=*/true);
    }
  } else if (const clang::ArrayType *at = m_ast.getAsArrayType(qt)) {
    // An array the parser formed (e.g. the `const char16_t[6]` result type of a
    // `u"hello"` string literal). Map the element type recursively and rebuild
    // the array so the result type can be sized. A constant array carries its
    // element count; an incomplete array (`char[]`) has no bound.
    if (CompilerType element = Convert(at->getElementType())) {
      std::optional<uint64_t> num_elements;
      if (const auto *cat = llvm::dyn_cast<clang::ConstantArrayType>(at))
        num_elements = cat->getSize().getZExtValue();
      return clike::Builder(m_target).CreateArrayType(element, num_elements);
    }
  }
  return {};
}

static clike::CallingConvention FromClangCallingConv(clang::CallingConv cc) {
  switch (cc) {
  case clang::CC_X86StdCall:
    return clike::CallingConvention::X86StdCall;
  case clang::CC_X86FastCall:
    return clike::CallingConvention::X86FastCall;
  case clang::CC_X86ThisCall:
    return clike::CallingConvention::X86ThisCall;
  case clang::CC_X86VectorCall:
    return clike::CallingConvention::X86VectorCall;
  case clang::CC_X86Pascal:
    return clike::CallingConvention::X86Pascal;
  case clang::CC_X86RegCall:
    return clike::CallingConvention::X86RegCall;
  case clang::CC_Win64:
    return clike::CallingConvention::Win64;
  case clang::CC_X86_64SysV:
    return clike::CallingConvention::X86_64SysV;
  default:
    return clike::CallingConvention::C;
  }
}

CompilerType
ClangTypeConverter::ConvertFunctionProto(const clang::FunctionProtoType *fpt) {
  CompilerType ret = Convert(fpt->getReturnType());
  if (!ret)
    return {};
  std::vector<CompilerType> params;
  for (clang::QualType param : fpt->param_types()) {
    CompilerType clike_param = Convert(param);
    if (!clike_param)
      return {};
    params.push_back(clike_param);
  }
  return clike::Builder(m_target).CreateFunctionType(
      ret, params, fpt->isVariadic(), /*use_void_for_empty_params=*/false,
      /*param_names=*/{}, FromClangCallingConv(fpt->getCallConv()));
}

CompilerType
ClangTypeConverter::ConvertObjCInterface(const clang::ObjCInterfaceDecl *decl,
                                         bool complete) {
  // Key by the definition when one exists (so a forward declaration and the
  // definition unify), otherwise the canonical decl.
  const clang::ObjCInterfaceDecl *def = decl->getDefinition();
  const clang::ObjCInterfaceDecl *key = def ? def : decl->getCanonicalDecl();

  CompilerType iface;
  auto found = m_objc_ifaces.find(key);
  if (found != m_objc_ifaces.end()) {
    iface = found->second;
  } else {
    clike::Builder builder(m_target);
    iface = builder.CreateObjCInterfaceType(
        builder.GetGlobalScope(), key->getName(), /*byte_size=*/std::nullopt);
    // Register before recursing so a cycle (a method referring back to this
    // class, or a superclass chain) terminates.
    m_objc_ifaces[key] = iface;
  }

  // Populate the full definition at most once, and only when asked (a class a
  // signature merely refers to through a pointer stays a forward declaration).
  if (complete && def && m_objc_completed.insert(key).second)
    FillObjCInterface(def, iface);
  return iface;
}

void ClangTypeConverter::FillObjCInterface(const clang::ObjCInterfaceDecl *def,
                                           CompilerType iface_ct) {
  auto *iface = llvm::dyn_cast_or_null<clike::ObjCInterfaceType>(
      TypeSystemClike::GetClikeType(iface_ct.GetOpaqueQualType()));
  if (!iface)
    return;
  clike::Builder builder(m_target);

  // Superclass (a name-only forward declaration is enough; it completes on
  // demand like any other interface).
  if (const clang::ObjCInterfaceDecl *super = def->getSuperClass()) {
    CompilerType super_ct = ConvertObjCInterface(super, /*complete=*/false);
    if (super_ct)
      builder.SetObjCSuperClass(
          *iface, *TypeSystemClike::GetClikeType(super_ct.GetOpaqueQualType()));
  }

  // Ivars. The offsets a module header carries are not authoritative (the ObjC
  // runtime owns the non-fragile layout), but clang lays ObjC interfaces out
  // itself, so a nominal 0 offset is fine here.
  for (const clang::ObjCIvarDecl *ivar : def->ivars()) {
    CompilerType ivar_type = Convert(ivar->getType());
    if (!ivar_type)
      continue;
    builder.AddField(
        *iface, builder.GetIdentifier(ivar->getName()),
        TypeSystemClike::GetClikeType(ivar_type.GetOpaqueQualType()),
        /*byte_offset=*/0);
  }

  // Methods declared directly on this interface.
  for (const clang::ObjCMethodDecl *method : def->methods())
    AddObjCMethod(*iface, def, method);

  // Property accessor methods (`@property NSUInteger length;` -> `-length`),
  // which a bare `def->methods()` may not list. Their typedef'd return types
  // are exactly what the runtime path can't recover.
  for (const clang::ObjCPropertyDecl *prop : def->properties()) {
    if (const clang::ObjCMethodDecl *getter = prop->getGetterMethodDecl())
      AddObjCMethod(*iface, def, getter);
    if (const clang::ObjCMethodDecl *setter = prop->getSetterMethodDecl())
      AddObjCMethod(*iface, def, setter);
  }

  builder.SetRecordComplete(*iface);
  // These methods came straight from the module, not from lazily-parsed debug
  // info, so mark them parsed to keep CompleteMemberFunctions a no-op.
  builder.SetRecordMemberFunctionsParsed(*iface);
}

void ClangTypeConverter::AddObjCMethod(clike::ObjCInterfaceType &iface,
                                       const clang::ObjCInterfaceDecl *def,
                                       const clang::ObjCMethodDecl *method) {
  // A related result type (`instancetype`, `init`/`alloc` family) is stored as
  // a placeholder `id` return; see ObjCMethod::returns_instancetype.
  const bool returns_instancetype = method->hasRelatedResultType();
  CompilerType ret;
  if (returns_instancetype)
    ret = m_target.GetBasicTypeFromAST(lldb::eBasicTypeObjCID);
  else
    ret = Convert(method->getReturnType());
  if (!ret)
    return;
  std::vector<CompilerType> params;
  for (const clang::ParmVarDecl *param : method->parameters()) {
    CompilerType param_type = Convert(param->getType());
    if (!param_type)
      return;
    params.push_back(param_type);
  }
  clike::Builder builder(m_target);
  CompilerType fn =
      builder.CreateFunctionType(ret, params, method->isVariadic());
  if (!fn)
    return;

  // Format the name exactly like the DWARF/runtime path so a merge can dedup by
  // full name: `[+-][Class selector]`.
  std::string name = (method->isClassMethod() ? "+[" : "-[");
  name += def->getNameAsString();
  name += ' ';
  name += method->getSelector().getAsString();
  name += ']';

  clike::Builder::ObjCMethodInfo info;
  info.name = name;
  info.function_type = fn;
  info.is_class_method = method->isClassMethod();
  info.is_variadic = method->isVariadic();
  info.is_direct = method->isDirectMethod();
  info.returns_instancetype = returns_instancetype;
  builder.AddObjCMethod(iface, info);
}
