//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ClangASTGeneratorTestUtils.h"

#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"

using namespace lldb_private;

void ClangASTGeneratorTestUtils::SetUp() {
  lang_opts.CPlusPlus = true;
  lang_opts.CPlusPlus11 = true;
  // Laying out a record (getASTRecordLayout -> FinishLayout) can report a
  // diagnostic, and a DiagnosticsEngine with no consumer asserts
  // ("DiagnosticClient not set!") as soon as one is. Mirrors what
  // ClangASTGenerator::ComputeVBaseOffsetOffset does for its throwaway
  // context.
  diagnostics.setClient(new clang::IgnoringDiagConsumer(),
                        /*ShouldOwnClient=*/true);
  auto target_options = std::make_shared<clang::TargetOptions>();
  target_options->Triple = "x86_64-pc-linux-gnu";
  if (clang::TargetInfo *target_info = clang::TargetInfo::CreateTargetInfo(
          ast.getDiagnostics(), *target_options))
    ast.InitBuiltinTypes(*target_info);
}
