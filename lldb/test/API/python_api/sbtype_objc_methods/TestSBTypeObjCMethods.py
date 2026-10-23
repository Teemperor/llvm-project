"""
Test the SBType member function API on Objective-C interfaces.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestCase(TestBase):
    @skipUnlessDarwin
    @add_test_categories(["typesystem-clike"])
    def test(self):
        self.build_and_run()
        foo_type = self.frame().FindVariable("foo").GetType().GetPointeeType()
        self.assertEqual(foo_type.GetNumberOfMemberFunctions(), 2)

        method = foo_type.GetMemberFunctionAtIndex(0)
        self.assertEqual(method.GetName(), "addInt:char:")
        self.assertEqual(method.GetKind(), lldb.eMemberFunctionKindInstanceMethod)
        self.assertEqual(method.GetReturnType().GetName(), "int")
        self.assertEqual(method.GetNumberOfArguments(), 2)
        self.assertEqual(method.GetArgumentTypeAtIndex(1).GetName(), "char")

        method = foo_type.GetMemberFunctionAtIndex(1)
        self.assertEqual(method.GetName(), "classMethod")
        self.assertEqual(method.GetKind(), lldb.eMemberFunctionKindStaticMethod)
        self.assertEqual(method.GetReturnType().GetName(), "float")

    @skipUnlessDarwin
    @add_test_categories(["typesystem-clike"])
    def test_builtin_types(self):
        """`id`, `Class` and `SEL` are pointers to complete types."""
        self.build_and_run()
        for var_name, type_name in [("obj", "id"), ("cls", "Class"), ("sel", "SEL")]:
            var = self.frame().FindVariable(var_name, lldb.eNoDynamicValues)
            t = var.GetType()
            self.assertEqual(t.GetName(), type_name)
            pointee = t.GetCanonicalType().GetPointeeType()
            self.assertTrue(pointee.IsValid(), type_name)
            self.assertTrue(pointee.IsTypeComplete(), type_name)
