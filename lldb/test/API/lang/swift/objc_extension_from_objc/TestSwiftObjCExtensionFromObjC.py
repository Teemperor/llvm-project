import lldb
from lldbsuite.test.lldbtest import *
from lldbsuite.test.decorators import *
import lldbsuite.test.lldbutil as lldbutil


class TestSwiftObjCExtensionFromObjC(TestBase):
    NO_DEBUG_INFO_TESTCASE = True

    def check_expressions(self):
        lldbutil.run_to_source_breakpoint(
            self, "break here", lldb.SBFileSpec("main.m")
        )
        self.expect_expr("device.nativeArchitecture", result_summary='@"arm64e"')
        # The runtime only provides an "id" return type, so these rely on the
        # dynamic type to produce a summary.
        self.expect(
            "expression -- device.nativeArchitectureNonnull", substrs=['@"arm64e"']
        )
        self.expect(
            "expression -- [device nativeArchitectureNonnull]", substrs=['@"arm64e"']
        )
        self.expect("expression -- device.categoryProperty", substrs=['@"category"'])
        self.expect(
            "expression -- [device categoryProperty]", substrs=['@"category"']
        )
        self.expect(
            "expression -O -- device.nativeArchitectureNonnull", substrs=["arm64e"]
        )

    @requireSwiftObjCInterop
    @requireNotEmbeddedSwift
    @swiftTest
    def test(self):
        """Methods known only to the Objective-C runtime, because they are
        implemented in a Swift @objc extension or in a category without debug
        info, are callable from Objective-C expressions even though DWARF
        describes the complete @interface of the class."""
        self.build()
        self.check_expressions()

    @requireSwiftObjCInterop
    @requireNotEmbeddedSwift
    @swiftTest
    @expectedFailureAll(bugnumber="rdar://175992122")
    def test_no_category_merging(self):
        """Same as test(), but the runtime attaches the categories at load
        time instead of the linker merging them into the class."""
        self.build(dictionary={"LD_EXTRAS": "-Xlinker -no_objc_category_merging"})
        self.check_expressions()
