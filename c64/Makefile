TARGET = c64
TYPE = ps-exe

SRCS = \
c64.cpp \
c64jit.cpp \
c64main.cpp \
disc.cpp \
render.cpp \
sid.cpp \
sidout.cpp \

CPPFLAGS += -I.. -I../nugget
CXXFLAGS = -std=c++20
CPPFLAGS += $(EXTRA)
BUILD ?= ReleaseFast

# A failed checksum or extraction must not leave trex.zip/trex.prg behind for a
# retry to treat as up to date.
.DELETE_ON_ERROR:

# The ROMs are MEGA65 Open ROMs (LGPL-3), fetched at build time rather than
# kept in this tree. Pinned to a commit so the build is reproducible.
OPENROMS_URL = https://raw.githubusercontent.com/MEGA65/open-roms/f9a1bab1fddc99aeb872ca7c15dac71197c86ac7/bin

include ../nugget/psyqo/psyqo.mk

basic_generic.rom kernal_generic.rom chargen_openroms.rom:
	curl -sSLf -o $@ $(OPENROMS_URL)/$@

roms.h: basic_generic.rom kernal_generic.rom chargen_openroms.rom
	( xxd -i -n c_basic basic_generic.rom; xxd -i -n c_kernal kernal_generic.rom; \
	  xxd -i -n c_chargen chargen_openroms.rom ) | sed 's/^unsigned char/static const unsigned char/; /_len =/d' > $@

c64main.o c64main.dep: roms.h

# GAME=trex builds in T-Rex 64 by Maciej Malecki (MIT licence,
# https://github.com/maciejmalecki/trex64), fetched from its release.
ifeq ($(GAME),trex)
PRG = trex
CPPFLAGS += -DC64_GAME
trex.zip:
	curl -sSLf -o $@ https://github.com/maciejmalecki/trex64/releases/download/1.0.2/trex.zip
	echo "f3b16db9b0811041f42f64503ff2abe253d9a53f93e296cbbd33792ccaed958a  $@" | sha256sum -c -
trex.prg: trex.zip
	unzip -p $< rex.prg > $@
endif

# PRG=<name> builds prg/<name>.c with cc65 into the program and starts it once the
# machine reaches READY. Without either, GAME.PRG is loaded from the disc. The KERNAL is all a cc65 program needs.
ifdef PRG
CL65 ?= cl65
CPPFLAGS += -DC64_PRG
ifndef GAME
$(PRG).prg: prg/$(PRG).c
	$(CL65) -t c64 -O -o $@ $<
endif
prg.h: $(PRG).prg
	xxd -i -n c_prg $< | sed 's/^unsigned char/static const unsigned char/; s/^unsigned int/static const unsigned int/' > $@
c64main.o c64main.dep: prg.h
endif
