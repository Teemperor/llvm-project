"""
Test type aliases and alias templates from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesTypeAlias(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        self.expect_var_path(
            "thing", type="ThingAlias", children=[ValueCheck(name="value", value="1")]
        )
        self.expect_var_path(
            "int_wrapper",
            type="IntWrapper",
            children=[ValueCheck(name="value", value="2")],
        )
        self.expect_var_path(
            "char_wrapper",
            type="WrapperAlias<char>",
            children=[ValueCheck(name="value", value="'c'")],
        )
        self.expect_var_path(
            "unnamed", type="ns::Unnamed", children=[ValueCheck(name="a", value="3")]
        )

        frame = self.frame()
        for name, canonical in [
            ("thing", "Thing"),
            ("int_wrapper", "Wrapper<int>"),
            ("char_wrapper", "Wrapper<char>"),
        ]:
            self.assertEqual(
                frame.FindVariable(name).GetType().GetCanonicalType().GetName(),
                canonical,
            )
        self.assertTrue(frame.FindVariable("unnamed").GetType().IsTypeComplete())

        self.expect_expr(
            "thing.value + int_wrapper.value", result_type="int", result_value="3"
        )
        self.expect_expr("char_wrapper.value", result_type="char", result_value="'c'")
        self.expect_expr("unnamed.a", result_type="int", result_value="3")
        self.expect_expr("sizeof(IntWrapper)", result_value="4")
