//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCRATCHTYPESYSTEMCLIKE_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCRATCHTYPESYSTEMCLIKE_H

#include "TypeSystemClike.h"

#include "lldb/Expression/Expression.h"
#include "lldb/lldb-forward.h"

#include <memory>
#include <string>
#include <vector>

namespace lldb_private {

class Address;
class EvaluateExpressionOptions;
class PersistentExpressionState;
class Target;
class UtilityFunction;
class ValueList;

/// The per-Target TypeSystemClike, owning types not tied to a module
/// (expression results, persistent variables, types rebuilt from the ObjC
/// runtime). Created by TypeSystemClang::CreateInstance when TypeSystemClike is
/// enabled, piggybacking on the Clang plugin's language registration.
class ScratchTypeSystemClike : public TypeSystemClike {
  static char ID;

public:
  /// \p opts must already have been derived from a real target; use Create
  /// below rather than deriving them at the call site.
  ScratchTypeSystemClike(Target &target, clike::LanguageOpts opts);
  ~ScratchTypeSystemClike() override;

  /// The scratch type system for \p target, or an error if language options
  /// cannot be derived for \p triple (see
  /// clike::LanguageOpts::Create).
  static llvm::Expected<lldb::TypeSystemSP> Create(Target &target,
                                                   llvm::Triple triple);

  bool isA(const void *ClassID) const override {
    return ClassID == &ID || TypeSystemClike::isA(ClassID);
  }
  static bool classof(const TypeSystem *ts) { return ts->isA(&ID); }

  // Expressions are parsed by the Clang expression parser;
  // ClikeExpressionDeclMap translates types into its AST and back. No scratch
  // TypeSystemClang is involved.
  UserExpression *GetUserExpression(llvm::StringRef expr,
                                    llvm::StringRef prefix,
                                    SourceLanguage language,
                                    Expression::ResultType desired_type,
                                    const EvaluateExpressionOptions &options,
                                    ValueObject *ctx_obj) override;

  FunctionCaller *GetFunctionCaller(const CompilerType &return_type,
                                    const Address &function_address,
                                    const ValueList &arg_value_list,
                                    const char *name) override;

  std::unique_ptr<UtilityFunction>
  CreateUtilityFunction(std::string text, std::string name) override;

  PersistentExpressionState *GetPersistentExpressionState() override;

protected:
  /// Scratch types are routinely built around module-owned types (e.g. a `T *`
  /// whose pointee a module owns), and modules call in here for ObjC runtime
  /// types, so lock every module in the target, the Clang modules they import,
  /// and whatever the base contributes.
  void
  AppendLockOrder(llvm::SmallVectorImpl<TypeSystemClike *> &out) const override;

  /// Images can join the target with an existing TypeSystemClike, which the
  /// global lock-order epoch wouldn't notice. So compare the images against
  /// AppendLockOrder's snapshot and bump the epoch when they differ.
  bool IsLockOrderStale() const override;

private:
  bool IsSnapshotOf(llvm::ArrayRef<lldb::ModuleSP> images) const;

  lldb::TargetWP m_target_wp;
  /// The target's images as of the last AppendLockOrder. Guarded by
  /// m_lock_order_mutex (only touched from AppendLockOrder/IsLockOrderStale).
  mutable std::vector<lldb::ModuleWP> m_lock_order_images;
  /// Persistent variables ($0, $foo, ...) for expressions evaluated in this
  /// scratch context. Created lazily.
  std::unique_ptr<PersistentExpressionState> m_persistent_variables;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_CLIKE_SCRATCHTYPESYSTEMCLIKE_H
