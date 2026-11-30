"""
Test records in namespaces from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesNamespace(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "global_thing",
            type="Thing",
            children=[ValueCheck(name="value", value="'g'")],
        )
        self.expect_var_path(
            "outer_thing",
            type="outer::Thing",
            children=[ValueCheck(name="value", value="1")],
        )
        self.expect_var_path(
            "inner_thing",
            type="outer::inner::Thing",
            children=[ValueCheck(name="value", value="2")],
        )
        self.expect_var_path(
            "versioned",
            type="outer::Versioned",
            children=[ValueCheck(name="version", value="3")],
        )
        self.expect_var_path(
            "internal", type="Internal", children=[ValueCheck(name="hidden", value="4")]
        )

        frame = self.frame()
        self.assertEqual(
            frame.FindVariable("versioned").GetType().GetName(), "outer::v1::Versioned"
        )
        self.assertEqual(
            frame.FindVariable("internal").GetType().GetName(),
            "(anonymous namespace)::Internal",
        )

        self.expect_expr(
            "outer_thing.value + inner_thing.value",
            result_type="long",
            result_value="3",
        )
        self.expect_expr("sizeof(outer::inner::Thing)", result_value="8")
        self.expect_expr("sizeof(::Thing)", result_value="1")
