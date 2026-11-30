"""
Test records from Clang submodules with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesSubmodule(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "right",
            type="RightThing",
            children=[
                ValueCheck(
                    name="left",
                    type="LeftThing",
                    children=[ValueCheck(name="l", value="1")],
                ),
                ValueCheck(name="r", value="2"),
            ],
        )
        self.expect_var_path(
            "left", type="LeftThing", children=[ValueCheck(name="l", value="3")]
        )

        self.expect_expr("right.left.l + left.l", result_type="int", result_value="4")
        self.assertEqual(self.target().FindFirstType("RightThing").GetByteSize(), 8)
