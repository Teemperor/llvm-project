"""
Test that an enum that -gmodules debug info only declares in the object file
(inside a DW_TAG_module) gets its enumerators from the Clang module's debug
info.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestGModulesEnumFromModule(TestBase):
    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        self.expect_var_path("color", type="Color", value="Green")
        self.expect_var_path("scoped", type="Scoped", value="Positive")

        color_type = self.frame().FindVariable("color").GetType()
        self.assertEqual(color_type.GetEnumMembers().GetSize(), 3)

        self.expect_expr("color", result_type="Color", result_value="Green")
        self.expect_expr("scoped", result_type="Scoped", result_value="Positive")
