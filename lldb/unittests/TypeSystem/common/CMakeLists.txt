add_lldb_unittest(TypeSystemCommonTests
  CStructTypeBuilderTest.cpp

  LINK_LIBS
    lldbHost
    lldbSymbol
    lldbUtilityHelpers
    lldbPluginTypeSystemClang
    lldbPluginTypeSystemClike
    lldbPluginTypeSystemCommon
    LLVMTestingSupport
  )
