OBJC_SOURCES := main.m NoDebugInfo.m
SWIFT_SOURCES := Extension.swift
SWIFT_OBJC_INTEROP := 1
SWIFT_BRIDGING_HEADER := Device.h
SWIFT_PRECOMPILE_BRIDGING_HEADER := NO
SWIFT_OBJC_HEADER := Extension-Swift.h
SWIFTFLAGS_EXTRAS := -parse-as-library
CFLAGS_EXTRAS = -fobjc-arc -I$(BUILDDIR)

all: Extension.swift.o $(EXE)

include Makefile.rules

main.o: Extension.swift.o

NoDebugInfo.o: NoDebugInfo.m
	$(CC) $(CFLAGS_NO_DEBUG) -c -o $@ $<
