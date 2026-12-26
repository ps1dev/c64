# Programs for the PC, from C++ sources, on Linux, and on Windows from a plain prompt. Set
# before including this:
#   PROGRAMS     programs to build, each as build/<name>
#   SRCS_<name>  its sources, with paths from the Makefile
#   DEFS_<name>  its -D and -I options
# `make check-<name>` runs one of them with $(ARGS_<name>), and fails if it returns non-zero.
# Every program also depends on the machine's headers. The ROMs are fetched next to the
# Makefile: list $(ROMS) as a prerequisite of what reads them.
all:

MK   := $(dir $(lastword $(MAKEFILE_LIST)))
ROOT := $(MK)..

OPENROMS_URL := https://raw.githubusercontent.com/MEGA65/open-roms/f9a1bab1fddc99aeb872ca7c15dac71197c86ac7/bin
ROMS := basic_generic.rom kernal_generic.rom chargen_openroms.rom

# MSYS2 and Cygwin have their own make and a Unix shell. Every other make on Windows gets cmd.exe.
ifeq ($(OS),Windows_NT)
ifeq (,$(findstring msys,$(MAKE_HOST))$(findstring cygwin,$(MAKE_HOST)))
WINDOWS := 1
SHELL   := cmd.exe
endif
endif

empty :=
space := $(empty) $(empty)
HOST_CXX := $(CXX)

ifdef WINDOWS
EXE    := .exe
native  = $(subst /,\,$(1))
run     = $(call native,$(1))$(EXE)
rmtree  = if exist "$(1)" rmdir /s /q "$(1)"

define NO_HOST_CXX
no C++ compiler found.
Install Visual Studio, or its Build Tools, with the "Desktop development with C++" workload:
    winget install Microsoft.VisualStudio.2022.BuildTools --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"
or name another compiler, as in: make CXX=clang++
endef

# windows-tools.cmd answers in key=value words with '?' for a space, answer reads one of them back.
answer = $(subst ?,$(space),$(patsubst $(1)=%,%,$(filter $(1)=%,$(2))))

# cl only works in the environment Visual Studio's own prompts set up. Outside of one, ask Visual
# Studio for that environment here, once, and hand it to every command below.
ifneq (,$(filter-out clean,$(or $(MAKECMDGOALS),all)))
ifneq (,$(filter default,$(origin CXX))$(filter cl cl.exe,$(CXX)))
ifdef VCToolsInstallDir
HOST_CXX := cl
else
HOST_FOUND := $(shell cmd.exe /d /c $(call native,$(MK)windows-tools.cmd))
ifneq (,$(filter cl=%,$(HOST_FOUND)))
HOST_CXX := "$(call answer,cl,$(HOST_FOUND))"
export INCLUDE := $(call answer,include,$(HOST_FOUND))
export LIB     := $(call answer,lib,$(HOST_FOUND))
else ifneq (,$(filter gxx=1,$(HOST_FOUND)))
HOST_CXX := g++
else
$(error $(NO_HOST_CXX))
endif
endif
endif
endif
else
EXE    :=
run     = ./$(1)
rmtree  = rm -rf $(1)
endif

# One command from the sources to the program. cl leaves its objects in a folder of the program's own.
ifneq (,$(filter cl clang-cl,$(basename $(notdir $(subst ",,$(HOST_CXX))))))
CXXFLAGS ?= -O2
build_program = $(if $(wildcard build/$(1).obj),,mkdir build\$(1).obj &&) $(HOST_CXX) -nologo $(CXXFLAGS) -std:c++20 -EHsc -utf-8 -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS $(DEFS_$(1)) $(SRCS_$(1)) -Fobuild/$(1).obj/ -Fe$@
else
CXXFLAGS ?= -O2 -Wall
build_program = $(HOST_CXX) $(CXXFLAGS) -std=c++20 $(DEFS_$(1)) -o $@ $(SRCS_$(1))
endif

HEADERS := $(wildcard $(ROOT)/c64/*.hh $(ROOT)/m6502bench/*.hh *.hh)

all: $(PROGRAMS:%=build/%$(EXE))

.SECONDEXPANSION:
$(PROGRAMS:%=build/%$(EXE)): build/%$(EXE): $$(SRCS_$$*) $(HEADERS) | build
	$(call build_program,$*)

$(PROGRAMS:%=check-%): check-%: build/%$(EXE)
	$(call run,build/$*) $(ARGS_$*)

$(ROMS):
	curl -sSLf -o $@ $(OPENROMS_URL)/$@

build:
	mkdir build

clean:
	$(call rmtree,build)

.DELETE_ON_ERROR:
.PHONY: all clean $(PROGRAMS:%=check-%)
