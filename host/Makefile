# The machine, the PlayStation renderer and the reference renderer, on the host.
CXX ?= g++
CXXFLAGS ?= -O2 -Wall
CXXFLAGS += -std=c++20 -DC64_REF -Istub
OPENROMS_URL = https://raw.githubusercontent.com/MEGA65/open-roms/f9a1bab1fddc99aeb872ca7c15dac71197c86ac7/bin
ROMS = basic_generic.rom kernal_generic.rom chargen_openroms.rom

all: run listen $(ROMS)

run: run.cpp ../c64/sid.cpp ../c64/sid.hh gpu.cpp stub/psyqo/gpu.hh vicref.cpp vicref.hh ../c64/render.cpp ../c64/render.hh ../c64/c64.cpp ../c64/c64.hh ../c64/idle.hh ../c64/palette.hh ../m6502bench/m6502.hh
	$(CXX) $(CXXFLAGS) -o $@ run.cpp gpu.cpp vicref.cpp ../c64/render.cpp ../c64/c64.cpp ../c64/sid.cpp

listen: listen.cpp ../c64/c64.cpp ../c64/c64.hh ../c64/idle.hh ../c64/sid.cpp ../c64/sid.hh ../m6502bench/m6502.hh
	$(CXX) $(CXXFLAGS) -DC64_HOST_ONLY -o $@ listen.cpp ../c64/c64.cpp ../c64/sid.cpp

$(ROMS):
	curl -sSLf -o $@ $(OPENROMS_URL)/$@

clean:
	rm -f run listen

.PHONY: all clean
