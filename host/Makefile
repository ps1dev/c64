# The machine and its reference renderer, on the host.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall
CXXFLAGS += -std=c++20 -DC64_REF
OPENROMS_URL = https://raw.githubusercontent.com/MEGA65/open-roms/f9a1bab1fddc99aeb872ca7c15dac71197c86ac7/bin
ROMS = basic_generic.rom kernal_generic.rom chargen_openroms.rom

all: run $(ROMS)

run: run.cpp vicref.cpp vicref.hh ../c64/c64.cpp ../c64/c64.hh ../c64/palette.hh ../m6502bench/m6502.hh
	$(CXX) $(CXXFLAGS) -o $@ run.cpp vicref.cpp ../c64/c64.cpp

$(ROMS):
	curl -sSLf -o $@ $(OPENROMS_URL)/$@

clean:
	rm -f run

.PHONY: all clean
