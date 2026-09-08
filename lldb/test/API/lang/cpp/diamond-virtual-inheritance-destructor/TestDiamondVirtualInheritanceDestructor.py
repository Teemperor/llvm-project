"""
Test calling a virtual method on a virtual-inheritance diamond whose classes
only have implicit virtual destructors. Each must be modeled as a member
function, or Clang's VTableBuilder asserts in MakeUnusedFunction.
"""

import lldb
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestDiamondVirtualInheritanceDestructor(TestBase):
    def test(self):
        # TypeSystemClang hits the same Clang VTableBuilder crash here, which
        # would abort the whole dotest process, so skip rather than
        # expectedFailure when TypeSystemClike is disabled.
        if not self.dbg.GetSetting(
            "symbols.experimental.enable-typesystem-clike"
        ).GetBooleanValue():
            self.skipTest(
                "TypeSystemClang crashes on this diamond-virtual-inheritance "
                "shape (VTableBuilder MakeUnusedFunction assert on an "
                "implicit virtual destructor); out of scope, not fixed here"
            )

        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        self.expect_expr("g_policy.weight()", result_type="int", result_value="3")
