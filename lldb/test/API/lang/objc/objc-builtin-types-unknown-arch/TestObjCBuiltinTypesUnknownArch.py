"""
Test that LLDB doesn't crash when it parses the Objective-C 'id', 'Class' and
'SEL' typedefs from a module for which clang has no TargetInfo.

Without a TargetInfo, TypeSystemClang never initializes the builtin types of
its ASTContext, so they are all null.
"""

import lldb
from lldbsuite.test.decorators import *
from lldbsuite.test.lldbtest import *
from lldbsuite.test import lldbutil


class TestObjCBuiltinTypesUnknownArch(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    def test(self):
        exe = self.getBuildArtifact("unknown-arch.o")
        self.yaml2obj("unknown-arch.yaml", exe)
        target = self.dbg.CreateTarget(exe)
        self.assertTrue(target, VALID_TARGET)
        self.assertEqual(target.GetTriple().split("-")[0], "unknown")

        # Setting a breakpoint by file and line looks up the declaration line
        # of the function, which parses the function type and with it the
        # 'id', 'Class' and 'SEL' typedefs of its parameters.
        bkpt = target.BreakpointCreateByLocation("main.m", 1)
        self.assertTrue(bkpt, VALID_BREAKPOINT)
        self.assertEqual(bkpt.GetNumLocations(), 1)

        # Parse the parameter types directly as well.
        func = bkpt.GetLocationAtIndex(0).GetAddress().GetFunction()
        self.assertTrue(func, "Found the function")
        self.assertEqual(func.GetName(), "takes_objc_types")
        func.GetType().GetFunctionArgumentTypes()
        for var in func.GetBlock().GetVariables(target, True, False, False):
            var.GetType().GetName()
