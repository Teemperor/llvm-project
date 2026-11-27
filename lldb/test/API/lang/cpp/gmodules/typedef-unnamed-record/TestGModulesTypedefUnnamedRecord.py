"""
Test a typedef of an unnamed record from a Clang module with -gmodules. The
object file's debug info only has the typedef and a nameless declaration of the
record, which can't be looked up by name, so the typedef itself has to be taken
from the module's debug info.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestGModulesTypedefUnnamedRecord(TestBase):
    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )

        self.expect_var_path(
            "s",
            type="UnnamedStruct",
            children=[
                ValueCheck(name="a", value="5"),
                ValueCheck(name="b", value="1.5"),
            ],
        )
        self.assertTrue(self.frame().FindVariable("s").GetType().IsTypeComplete())
        self.expect_var_path("u.i", value="3")

        self.expect_expr("s.a", result_type="int", result_value="5")
        self.expect_expr("sizeof(s)", result_value="8")
        self.expect_expr("u.i", result_type="int", result_value="3")
