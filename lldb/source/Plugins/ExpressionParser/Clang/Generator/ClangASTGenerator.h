//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H
#define LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H

#include "lldb/Symbol/CompilerType.h"
#include "lldb/lldb-forward.h"

#include "clang/AST/CharUnits.h"
#include "clang/AST/Type.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>

namespace clang {
class ASTContext;
class DeclContext;
class DeclarationName;
class NamespaceDecl;
class RecordDecl;
class CXXRecordDecl;
class FieldDecl;
class FunctionDecl;
class TagDecl;
class ObjCInterfaceDecl;
class LinkageSpecDecl;
} // namespace clang

namespace lldb_private {

class TypeSystemClike;

namespace clike {
class Type;
class PointerType;
class ReferenceType;
class CVQualifiedType;
class TypedefType;
class EnumType;
class ArrayType;
class ComplexType;
class PtrAuthType;
class RecordType;
class ObjCInterfaceType;
class Field;
struct StaticDataMember;
struct MemberFunction;
class Namespace;
class DeclarationContext;
class FunctionType;
struct ObjCMethod;
} // namespace clike

/// Synthesizes a Clang AST from TypeSystemClike types for LLDB's Clang-based
/// expression parser. Unlike the ASTImporter it never copies from another Clang
/// AST and doesn't depend on TypeSystemClang. Records are completed lazily, and
/// generated types are mapped back to their clike origin.
class ClangASTGenerator {
  // Reads the reverse map (m_reverse / m_cross_module_complete) and the
  // ASTContext to map generated Clang types back to their clike origin.
  friend class ClangTypeConverter;

public:
  explicit ClangASTGenerator(clang::ASTContext &ast) : m_ast(ast) {}
  /// Set the target whose modules are searched to complete a record that is
  /// only forward-declared in the module it was parsed from. Without a target
  /// such records stay forward declarations.
  void SetTarget(const lldb::TargetSP &target) { m_target = target; }

  /// Dump a Clang AST of \p records to \p output, keeping only records whose
  /// name contains \p filter if it is non-empty. The AST is synthesized into a
  /// throwaway clang::ASTContext for \p triple.
  static void DumpRecords(const llvm::Triple &triple,
                          llvm::ArrayRef<CompilerType> records,
                          llvm::raw_ostream &output, llvm::StringRef filter,
                          bool show_color);

  /// Compute the Itanium vbase-offset offset in bytes of virtual base \p vbase
  /// of \p derived via a throwaway clang layout for \p triple. Needed as
  /// dsymutil strips the DW_AT_data_member_location it is read from. Returns
  /// std::nullopt on failure or for non-Itanium ABIs.
  static std::optional<uint64_t>
  ComputeVBaseOffsetOffset(const llvm::Triple &triple,
                           const CompilerType &derived,
                           const CompilerType &vbase);

  /// Translate \p clike_type (a CompilerType owned by a TypeSystemClike) into a
  /// clang::QualType. Returns a null QualType on failure.
  clang::QualType Generate(const CompilerType &clike_type);

  /// Complete a record previously handed out by Generate(). Called by the
  /// external source when Clang requires the full definition. Returns true if
  /// \p tag_decl was created by this generator (and is now complete).
  bool CompleteRecord(clang::TagDecl *tag_decl);

  /// Complete an Objective-C interface (ivars, superclass) previously handed
  /// out by Generate(). Returns true if \p iface_decl was created by this
  /// generator.
  bool CompleteObjCInterface(clang::ObjCInterfaceDecl *iface_decl);

  /// Return the decl of the type \p name nested in \p record_decl, or null.
  /// Nested types are generated on lookup rather than when the record is
  /// completed, so self-referential nested types don't recurse infinitely.
  clang::NamedDecl *LookupNestedType(const clang::RecordDecl *record_decl,
                                     llvm::StringRef name);

  /// Provide the debug-info layout for a record created by this generator.
  /// Returns false when the record is unknown (letting Clang lay it out).
  bool LayoutRecord(
      const clang::RecordDecl *record_decl, uint64_t &size, uint64_t &alignment,
      llvm::DenseMap<const clang::FieldDecl *, uint64_t> &field_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &base_offsets,
      llvm::DenseMap<const clang::CXXRecordDecl *, clang::CharUnits>
          &vbase_offsets);

  /// Build a clang::FunctionDecl in the translation unit for a free function
  /// that the JIT resolves through \p asm_label. If \p is_extern_c is set the
  /// decl gets C language linkage, so it merges with the same `extern "C"`
  /// declaration in the expression prefix. Returns null on failure.
  clang::FunctionDecl *GenerateFunction(llvm::StringRef name,
                                        const CompilerType &function_clike_type,
                                        llvm::StringRef asm_label,
                                        bool is_extern_c = false);

  /// As above, but names the function with an explicit clang::DeclarationName
  /// (e.g. a CXXOperatorName for a free `operator==`) so operator syntax /
  /// overload resolution binds to it. Returns null on failure.
  clang::FunctionDecl *GenerateFunction(clang::DeclarationName name,
                                        const CompilerType &function_clike_type,
                                        llvm::StringRef asm_label);

  /// Build a variadic `__unknown_anytype ()` FunctionDecl for a code symbol
  /// without debug info. The expression must cast the call; the JIT resolves
  /// the callee by the symbol's load address.
  clang::FunctionDecl *GenerateGenericFunction(llvm::StringRef name);

  /// True while this generator is synthesizing decls. Adding decls to the
  /// translation unit triggers reentrant external lookups, which can be
  /// skipped while this is set.
  bool IsGenerating() const { return m_generation_depth != 0; }

  /// Register the clang::NamespaceDecl that the decl map created for the
  /// clike namespace \p clike_ns. Types whose declaration context is
  /// \p clike_ns are then generated inside \p clang_ns (rather than the
  /// translation unit) so their qualified names mangle correctly for the JIT.
  void RegisterNamespace(const clike::Namespace &clike_ns,
                         clang::NamespaceDecl *clang_ns);

  /// The clang DeclContext a type declared in \p clike_ns should be placed in:
  /// the translation unit for the global namespace, otherwise the
  /// clang::NamespaceDecl registered for \p clike_ns, which is created along
  /// with its enclosing namespaces if missing.
  clang::DeclContext *
  GetDeclContextForNamespace(const clike::Namespace *clike_ns);

  /// The clang::NamespaceDecl registered for \p clike_ns, or null. Unlike
  /// GetDeclContextForNamespace this never creates a decl, as a duplicate would
  /// be a redeclaration lacking the decl map's external visible storage.
  clang::NamespaceDecl *
  GetRegisteredNamespace(const clike::Namespace &clike_ns) const;

  /// The clike::Namespace that the generator-created \p clang_ns stands for, or
  /// null.
  const clike::Namespace *
  GetNamespaceForDecl(const clang::NamespaceDecl *clang_ns) const;

private:
  /// RAII marker for IsGenerating(): held for the duration of each public
  /// AST-synthesizing entry point (so nested/recursive generation stays
  /// "generating" until the outermost call returns).
  class GenerationGuard {
  public:
    explicit GenerationGuard(ClangASTGenerator &gen) : m_gen(gen) {
      ++m_gen.m_generation_depth;
    }
    ~GenerationGuard() { --m_gen.m_generation_depth; }
    GenerationGuard(const GenerationGuard &) = delete;
    GenerationGuard &operator=(const GenerationGuard &) = delete;

  private:
    ClangASTGenerator &m_gen;
  };

  /// Generate the clang type for \p clike_type, owned by \p ts. If \p
  /// build_template_spec is set, a template instantiation is built as a
  /// ClassTemplateSpecializationDecl so template-ids resolve. That requires
  /// completing the record, so only Generate() sets it.
  clang::QualType GenerateType(TypeSystemClike &ts, clike::Type &clike_type,
                               bool build_template_spec = false);

  /// GenerateType for the individual kinds of clike types.
  /// @{
  clang::QualType GenerateObjCInterfaceType(TypeSystemClike &ts,
                                            clike::ObjCInterfaceType &iface,
                                            clang::DeclContext *decl_ctx);
  clang::QualType GenerateRecordType(TypeSystemClike &ts,
                                     clike::RecordType &rec,
                                     clang::DeclContext *decl_ctx,
                                     bool build_template_spec);
  clang::QualType GeneratePointerType(TypeSystemClike &ts,
                                      clike::PointerType &ptr);
  clang::QualType GenerateReferenceType(TypeSystemClike &ts,
                                        clike::ReferenceType &ref);
  clang::QualType GenerateArrayType(TypeSystemClike &ts, clike::ArrayType &arr);
  clang::QualType GenerateTypedefType(TypeSystemClike &ts,
                                      clike::TypedefType &td,
                                      clang::DeclContext *decl_ctx);
  clang::QualType GenerateCVQualifiedType(TypeSystemClike &ts,
                                          clike::CVQualifiedType &cv);
  clang::QualType GeneratePtrAuthType(TypeSystemClike &ts,
                                      clike::PtrAuthType &pa);
  clang::QualType GenerateEnumType(TypeSystemClike &ts, clike::EnumType &en,
                                   clang::DeclContext *decl_ctx);
  clang::QualType GenerateFunctionType(TypeSystemClike &ts,
                                       clike::FunctionType &fn);
  clang::QualType GenerateComplexType(TypeSystemClike &ts,
                                      clike::ComplexType &cx);
  /// @}

  /// The clang DeclContext for types declared in \p clike_ctx: a NamespaceDecl
  /// or a generated CXXRecordDecl. Types declared in functions, or in records
  /// without a CXXRecordDecl, go into the translation unit.
  clang::DeclContext *
  GetDeclContextFor(TypeSystemClike &ts,
                    const clike::DeclarationContext &clike_ctx);

  /// Add \p decl to \p decl_ctx. Clang only allows adding a member to a
  /// record with a definition, so a type nested in a record that is still a
  /// forward declaration is only added once PopulateRecord starts the record's
  /// definition.
  void AddDeclToContext(clang::DeclContext *decl_ctx, clang::Decl *decl);

  /// Add the type \p decl nested in \p record, which must have a definition,
  /// to \p record.
  void AddNestedDecl(clang::CXXRecordDecl *record, clang::Decl *decl);

  /// Complete a record's fields/bases from its clike description.
  void PopulateRecord(clang::RecordDecl *record_decl);

  /// Delete \p decl's implicit copy constructor and assignment operator if it
  /// declares a move constructor or move assignment (C++11 [class.copy]p7,p18).
  /// Otherwise hasSimpleCopyConstructor() on records embedding \p decl asserts
  /// because Sema never computed it.
  void MarkImplicitCopyOpsDeletedByUserMove(clang::CXXRecordDecl *decl);

  /// Complete an Objective-C interface's ivars and superclass. Ivars are added
  /// as ObjCIvarDecls rather than FieldDecls so clang uses the ObjC runtime
  /// layout; a C++ record layout mishandles runtime-offset bitfield ivars.
  void PopulateObjCInterface(clang::ObjCInterfaceDecl *iface_decl);

  /// Add a single Objective-C method (\p method, owned by \p ts) to the
  /// generated \p iface_decl as an ObjCMethodDecl, so the expression parser can
  /// type-check and lower a message send. Mirrors
  /// TypeSystemClang::AddMethodToObjCObjectType.
  void AddObjCMethod(clang::ObjCInterfaceDecl *iface_decl, TypeSystemClike &ts,
                     const clike::ObjCMethod &method);

  /// If \p rec is incomplete and its definition lives in another module of the
  /// target, rebind \p ts and \p rec to that definition and return true.
  bool RedirectToCrossModuleDefinition(TypeSystemClike *&ts,
                                       clike::RecordType *&rec);

  /// If the ObjC runtime knows more ivars or methods than \p iface has (e.g.
  /// from a class extension in another image), rebind \p ts and \p iface to a
  /// scratch copy completed from the runtime and return true. Mirrors
  /// TypeSystemClike::GetRuntimeCompletedObjCType.
  bool
  RedirectObjCInterfaceToRuntimeDefinition(TypeSystemClike *&ts,
                                           clike::ObjCInterfaceType *&iface);

  /// Transport the interface \p class_name from an imported Clang module into a
  /// scratch TypeSystemClike returned through \p ts. Provides method signatures
  /// with their real typedefs, which runtime type encodings lack. Returns null
  /// if no imported module has the class.
  clike::ObjCInterfaceType *GetModuleObjCInterface(llvm::StringRef class_name,
                                                   TypeSystemClike *&ts);

  /// Generate \p rec, named \p name (\p full_name when qualified), as a
  /// class-template specialization. Returns a null type if \p rec isn't a
  /// template instantiation.
  clang::QualType GenerateTemplateSpecialization(TypeSystemClike &ts,
                                                 clike::RecordType &rec,
                                                 clang::TagTypeKind kind,
                                                 clang::DeclContext *decl_ctx,
                                                 llvm::StringRef name,
                                                 llvm::StringRef full_name);

  /// Build a ClassTemplateSpecializationDecl, with a synthesized
  /// ClassTemplateDecl, for the template instantiation \p rec so a template-id
  /// like `TestObj<int>` in an expression resolves. The decl is created as a
  /// forward declaration.
  clang::CXXRecordDecl *BuildClassTemplateSpecializationDecl(
      TypeSystemClike &ts, clike::RecordType &rec, clang::TagTypeKind kind,
      clang::DeclContext *decl_ctx, llvm::StringRef base_name);

  /// With `target.import-std-module`, take \p rec's specialization from the
  /// loaded std module, which has the bodies of inline member functions that
  /// have no symbols in the target. Returns null if unavailable.
  clang::CXXRecordDecl *
  TryGetStdModuleSpecialization(TypeSystemClike &ts, clike::RecordType &rec,
                                llvm::StringRef qualified_name,
                                llvm::StringRef base_name);

  /// Complete any record type embedded by value in \p qt (the type itself, or
  /// an array element) so it can be used as a base/field.
  void EnsureComplete(clang::QualType qt);

  /// Map a clike builtin type to a Clang builtin QualType.
  clang::QualType GenerateBuiltin(const clike::Type &clike_type);

  /// Create ParmVarDecls for \p func from the parameter types of \p function_qt
  /// (a FunctionProtoType). If \p clike_fn is non-null, each ParmVarDecl is
  /// given the corresponding parameter's declared name (so diagnostics can
  /// refer to it, e.g. "requires single argument 'x'").
  void BuildParams(clang::FunctionDecl *func, clang::QualType function_qt,
                   const clike::FunctionType *clike_fn = nullptr);

  /// Shared implementation of GenerateFunction. If \p is_extern_c is set the
  /// decl is placed in a shared `extern "C"` LinkageSpecDecl. \p clike_fn, if
  /// non-null, supplies the parameter names.
  clang::FunctionDecl *
  BuildFunction(clang::DeclarationName name, clang::QualType function_qt,
                llvm::StringRef asm_label, bool is_extern_c = false,
                const clike::FunctionType *clike_fn = nullptr);

  /// The shared `extern "C"` LinkageSpecDecl in the translation unit (created
  /// on first use), used to give transported C-module functions C language
  /// linkage.
  clang::DeclContext *GetOrCreateExternCContext();
  clang::LinkageSpecDecl *m_extern_c_decl = nullptr;

  clang::ASTContext &m_ast;

  /// Target whose modules are searched for a cross-module complete definition
  /// (see SetTarget / RedirectToCrossModuleDefinition). May be null.
  lldb::TargetSP m_target;

  /// Nonzero while inside a public AST-synthesizing entry point. See
  /// IsGenerating() / GenerationGuard.
  unsigned m_generation_depth = 0;

  /// clike::Type -> produced clang QualType (opaque pointer).
  llvm::DenseMap<clike::Type *, void *> m_generated;

  /// Named records generated so far, keyed by qualified name. Modules describe
  /// the same record with distinct clike::RecordTypes, which would otherwise
  /// become distinct, incompatible clang types, so by the ODR the first decl
  /// generated for a name is reused. Unnamed records are not entered.
  llvm::StringMap<void *> m_records_by_name;

  /// Like m_records_by_name, for Objective-C interfaces keyed by class name.
  /// The same class can come from the runtime, an imported module and debug
  /// info; without unifying them, name lookups become ambiguous.
  llvm::StringMap<clang::ObjCInterfaceDecl *> m_objc_interfaces_by_name;

  /// clike::Namespace -> the clang::NamespaceDecl the decl map created
  /// for it, so generated types are placed in the matching namespace.
  llvm::DenseMap<const clike::Namespace *, clang::NamespaceDecl *> m_namespaces;

  /// Reverse of m_namespaces for decls this generator created itself, so the
  /// decl map can recover the clike namespace behind a clang::NamespaceDecl it
  /// finds during a qualified lookup.
  llvm::DenseMap<const clang::NamespaceDecl *, const clike::Namespace *>
      m_namespace_decls;

  /// Reverse map: opaque QualType (quals included) -> originating
  /// clike::Type, so cv-qualified variants stay distinct.
  llvm::DenseMap<void *, clike::Type *> m_reverse;

  /// The TypeSystemClike owning each clike::Type in m_reverse, which holds its
  /// completion state (the scratch one has no SymbolFile).
  llvm::DenseMap<clike::Type *, TypeSystemClike *> m_type_owner;

  /// Maps a record completed from another module (see
  /// RedirectToCrossModuleDefinition) to its complete definition, so
  /// ClangTypeConverter sizes expression results from the definition.
  llvm::DenseMap<clike::Type *, CompilerType> m_cross_module_complete;

  /// Per-record bookkeeping for lazy completion and layout.
  struct RecordInfo {
    TypeSystemClike *ts = nullptr;
    clike::RecordType *clike_record = nullptr;
    clang::CXXRecordDecl *clang_decl = nullptr;
    bool completed = false;
    /// The record the layout was read from: clike_record or its definition in
    /// another module. LayoutRecord must use the same record as PopulateRecord,
    /// or Clang asserts on a size mismatch.
    clike::RecordType *layout_record = nullptr;
    /// Bit offset of every field added while populating this record, including
    /// the synthetic unnamed bitfields filling gaps of padding bitfields
    /// omitted by DWARF.
    llvm::DenseMap<const clang::FieldDecl *, uint64_t> field_bit_offsets;
    /// Byte offset of every non-virtual base added to this record. Recorded
    /// rather than recomputed from bases() because PopulateRecord may skip
    /// bases.
    llvm::DenseMap<const clang::CXXRecordDecl *, uint64_t> base_byte_offsets;
    /// Nested types (by unqualified name) already resolved and parented into
    /// this record via LookupNestedType, so a repeated lookup reuses the decl.
    llvm::StringMap<clang::NamedDecl *> nested_types;
  };
  // Values are held behind unique_ptr so a RecordInfo& stays valid across the
  // recursive GenerateType/completion calls that insert new entries here (a
  // DenseMap rehash would otherwise invalidate references into it).
  llvm::DenseMap<const clang::RecordDecl *, std::unique_ptr<RecordInfo>>
      m_records;

  /// Nested types created in a generated record before the record had a
  /// definition (see AddDeclToContext), added to it by PopulateRecord.
  llvm::DenseMap<const clang::RecordDecl *, llvm::SmallVector<clang::Decl *, 1>>
      m_pending_nested_decls;

  /// Per-interface bookkeeping for lazy completion of Objective-C classes,
  /// mirroring m_records but for ObjCInterfaceDecls (which are not RecordDecls
  /// so they don't route through m_records / CompleteRecord).
  struct ObjCInterfaceInfo {
    TypeSystemClike *ts = nullptr;
    clike::ObjCInterfaceType *clike_iface = nullptr;
    bool completed = false;
  };
  llvm::DenseMap<const clang::ObjCInterfaceDecl *,
                 std::unique_ptr<ObjCInterfaceInfo>>
      m_objc_interfaces;
  // Helpers of PopulateRecord.
  struct RecordLayoutState;
  clang::FieldDecl *AddField(TypeSystemClike &ts, RecordInfo &info,
                             const clike::Field &field,
                             RecordLayoutState &layout);
  void AddPaddingBitfield(RecordInfo &info, uint64_t bit_offset,
                          uint64_t bit_size);
  void AddBaseClasses(TypeSystemClike &ts, RecordInfo &info,
                      RecordLayoutState &layout);
  bool FitFieldStorage(RecordInfo &info, const clike::Field &field,
                       clang::QualType field_qt, uint64_t offset,
                       RecordLayoutState &layout, uint64_t &storage_bits,
                       bool &mark_no_unique_address);
  void AddStaticDataMember(TypeSystemClike &ts, clang::CXXRecordDecl *decl,
                           const clike::StaticDataMember &sm);
  void AddMemberFunction(TypeSystemClike &ts, clang::CXXRecordDecl *decl,
                         const clike::MemberFunction &mf);
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_EXPRESSIONPARSER_CLANG_GENERATOR_CLANGASTGENERATOR_H
