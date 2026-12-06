"""
Test reading a virtual base whose DW_AT_data_member_location expression
doesn't have the canonical Itanium form.
"""

import lldb
from lldbsuite.test.lldbtest import *
from lldbsuite.test.decorators import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    @skipIfWindows
    @add_test_categories(["typesystem-clike"])
    def test(self):
        self.build()
        lldbutil.run_to_source_breakpoint(
            self, "// break here", lldb.SBFileSpec("main.cpp")
        )
        self.runCmd("settings set target.prefer-dynamic-value no-dynamic-values")

        vbase = ValueCheck(
            type="VBase", children=[ValueCheck(name="vbase_value", value="1")]
        )
        self.expect_expr(
            "*right",
            result_type="Right",
            result_children=[vbase, ValueCheck(name="right_value", value="3")],
        )
        self.expect_var_path("right->vbase_value", value="1")
