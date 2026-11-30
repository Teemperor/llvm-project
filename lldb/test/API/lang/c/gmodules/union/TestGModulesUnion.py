"""
Test unions from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesUnion(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path("number.i", value="16909060")
        self.expect_var_path("tagged.value.f", value="2.5")
        self.expect_var_path(
            "halves.parts",
            children=[
                ValueCheck(name="lo", value="1"),
                ValueCheck(name="hi", value="2"),
            ],
        )
        self.expect_var_path("halves.whole", value="131073")

        self.expect_expr("tagged.value.f", result_type="float", result_value="2.5")
        self.expect_expr("halves.parts.hi", result_type="short", result_value="2")
        self.expect_expr("sizeof(union Number)", result_value="4")

        number_type = self.target().FindFirstType("Number")
        self.assertTrue(number_type.IsTypeComplete())
        self.assertEqual(number_type.GetNumberOfFields(), 3)
