"""
Test SBType::GetStaticFieldWithName.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    @add_test_categories(["typesystem-clike"])
    def test(self):
        self.build_and_run()
        a_type = self.frame().FindVariable("a").GetType()

        s_var = a_type.GetStaticFieldWithName("s_var")
        self.assertTrue(s_var)
        self.assertEqual(s_var.GetName(), "s_var")
        self.assertEqual(s_var.GetType().GetName(), "int")
        self.assertFalse(s_var.GetConstantValue(self.target()))

        s_const = a_type.GetStaticFieldWithName("s_const")
        self.assertTrue(s_const)
        self.assertEqual(s_const.GetType().GetName(), "const long")
        self.assertEqual(s_const.GetConstantValue(self.target()).GetValueAsSigned(), 47)

        self.assertFalse(a_type.GetStaticFieldWithName("member"))
