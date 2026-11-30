"""
Test typedefs from a Clang module with -gmodules.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *


class TestGModulesTypedef(TestBase):
    SHARED_BUILD_TESTCASE = False

    @add_test_categories(["gmodules", "typesystem-clike"])
    def test(self):
        self.build_and_run()

        pair = [ValueCheck(name="x"), ValueCheck(name="y")]
        self.expect_var_path("point", type="PairT", children=pair)
        self.expect_var_path("chain", type="PairChain", children=pair)
        self.expect_var_path("ptr", type="PairPtr")
        self.expect_var_path("*ptr", type="Pair", children=pair)
        self.expect_var_path("integer", type="IntAlias", value="5")
        self.expect_var_path(
            "unnamed_struct",
            type="UnnamedStruct",
            children=[
                ValueCheck(name="a", value="6"),
                ValueCheck(name="b", value="1.5"),
            ],
        )
        self.expect_var_path("unnamed_union.i", value="7")
        self.expect_var_path("unnamed_enum", type="UnnamedEnum", value="Second")
        self.expect_var_path("local", type="LocalPair", children=pair)

        frame = self.frame()
        for name, canonical in [
            ("point", "Pair"),
            ("chain", "Pair"),
            ("ptr", "Pair *"),
            ("integer", "int"),
            ("op", "int (*)(int, int)"),
            ("local", "Pair"),
        ]:
            self.assertEqual(
                frame.FindVariable(name).GetType().GetCanonicalType().GetName(),
                canonical,
            )
        for name in ["unnamed_struct", "unnamed_union", "unnamed_enum"]:
            self.assertTrue(frame.FindVariable(name).GetType().IsTypeComplete())

        self.expect_expr("chain.y", result_type="int", result_value="4")
        self.expect_expr("unnamed_struct.b", result_type="float", result_value="1.5")
        self.expect_expr("sizeof(unnamed_struct)", result_value="8")
        self.expect_expr(
            "unnamed_enum", result_type="UnnamedEnum", result_value="Second"
        )
        self.expect_expr("op(2, 3)", result_type="int", result_value="5")
