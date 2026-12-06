CXX_SOURCES := main.cpp

include Makefile.rules

# Rewrite the `DW_OP_constu N` in the location expression of the virtual
# inheritance DIEs into the equivalent `DW_OP_litN DW_OP_nop`, so the
# vbase-offset-offset can't be read from the expression and has to be
# recomputed.
main.o: main.cpp
	$(CXX) $(CXXFLAGS) -S -o main.s $<
	perl -0pe 's/(\.byte\s+7\s+[;#] DW_AT_data_member_location\n\s+\.byte\s+18\n\s+\.byte\s+6\n)(\s+)\.byte\s+16\n\s+\.byte\s+(\d+)\n/$$1 . "$$2.byte\t" . (48 + $$3) . "\n$$2.byte\t150\n"/ge' main.s > main.patched.s
	$(CXX) $(CXXFLAGS) -c -o $@ main.patched.s
