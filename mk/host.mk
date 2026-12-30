# Programs for the PC, from C++ sources, on Linux, and on Windows from a plain prompt. Set
# before including this:
#   PROGRAMS     programs to build, each as build/<name>
#   SRCS_<name>  its sources, with paths from the Makefile
#   DEFS_<name>  its -D and -I options. The root of the repository is always on the path.
# `make check-<name>` runs one of them with $(ARGS_<name>), and fails if it returns non-zero.
# Every program also depends on the machine's headers, and the ROMs are fetched next to the Makefile.
#
# The programs named in TESTS instead of PROGRAMS are linked with GoogleTest and its main function.
# `make check` runs all of them, `make check-<name> GTEST_FILTER=Suite.Case` some cases of one.
# GoogleTest is fetched and compiled in build/ too.
all:

MK   := $(dir $(lastword $(MAKEFILE_LIST)))
ROOT := $(MK)..

OPENROMS_URL := https://raw.githubusercontent.com/MEGA65/open-roms/f9a1bab1fddc99aeb872ca7c15dac71197c86ac7/bin
ROMS := basic_generic.rom kernal_generic.rom chargen_openroms.rom

# The version is also in /.clangd.
GTEST_NAME   := googletest-1.18.0
GTEST_URL    := https://github.com/google/googletest/releases/download/v1.18.0/$(GTEST_NAME).tar.gz
GTEST_SHA256 := 6e3191c1455468b3fc35a417fb565c1c5071aee1b7e7f85e30cf48a98d37d8b5
GTEST        := build/$(GTEST_NAME)/googletest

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
rename  = move /y $(call native,$(1) $(2)) >nul
sha256  = certutil -hashfile $(call native,$(1)) SHA256 | findstr /i $(2)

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
rename  = mv $(1) $(2)
sha256  = echo "$(2)  $(1)" | sha256sum -c -
endif

# One command from the sources to the program. cl leaves its objects in a folder of the program's own.
ifneq (,$(filter cl clang-cl,$(basename $(notdir $(subst ",,$(HOST_CXX))))))
CXXFLAGS ?= -O2
OBJ       := .obj
compile    = $(HOST_CXX) -nologo $(CXXFLAGS) -I$(ROOT) -std:c++20 -EHsc -utf-8 -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS
build_program = $(if $(wildcard build/$(1).obj),,mkdir build\$(1).obj &&) $(compile) $(DEFS_$(1)) $(SRCS_$(1)) -Fobuild/$(1).obj/ -Fe$@
build_object  = $(compile) $(1) -c $(2) -Fo$@
else
CXXFLAGS ?= -O2 -Wall
OBJ       := .o
compile    = $(HOST_CXX) $(CXXFLAGS) -I$(ROOT) -std=c++20
build_program = $(compile) $(DEFS_$(1)) -o $@ $(SRCS_$(1))
build_object  = $(compile) $(1) -c $(2) -o $@
endif

HEADERS := $(wildcard $(ROOT)/c64/*.hh $(ROOT)/m6502bench/*.hh *.hh stub/*/*.hh)

ifdef TESTS
PROGRAMS   += $(TESTS)
HEADERS    += $(wildcard $(ROOT)/test/*.hh) $(MAKEFILE_LIST)
GTEST_OBJS := $(GTEST)/gtest-all$(OBJ) $(GTEST)/gtest_main$(OBJ)
GTEST_DEFS := -I$(GTEST)/include $(if $(WINDOWS),,-pthread)
$(foreach t,$(TESTS),$(eval SRCS_$(t) += $(GTEST_OBJS))$(eval DEFS_$(t) += $(GTEST_DEFS)))
# A filter or a program without a single test in it is an error.
export GTEST_FAIL_IF_NO_TEST_SELECTED := 1
endif

# cl names an object after its source, without the folder, and links only one of two with the same name.
names = $(basename $(notdir $(SRCS_$(1))))
$(foreach p,$(PROGRAMS),$(if $(filter-out $(words $(sort $(call names,$(p)))),$(words $(call names,$(p)))),\
    $(error two files in SRCS_$(p) have the same name, which does not build on Windows: $(SRCS_$(p)))))

all: $(PROGRAMS:%=build/%$(EXE)) $(ROMS)

.SECONDEXPANSION:
$(PROGRAMS:%=build/%$(EXE)): build/%$(EXE): $$(SRCS_$$*) $(HEADERS) | build
	$(call build_program,$*)

$(PROGRAMS:%=check-%): check-%: build/%$(EXE) $(ROMS)
	$(call run,build/$*) $(ARGS_$*)

ifdef TESTS
.PHONY: check
check: $(TESTS:%=check-%)

$(GTEST_OBJS): $(GTEST)/%$(OBJ): $(GTEST)/src/gtest_main.cc
	$(call build_object,$(GTEST_DEFS) -I$(GTEST),$(GTEST)/src/$*.cc)

# -m dates the files now, or they would be older than the archive and extracted every time.
$(GTEST)/src/gtest_main.cc: build/$(GTEST_NAME).tar.gz
	tar -xzmf $< -C build

build/$(GTEST_NAME).tar.gz: | build
	curl -sSLf --retry 3 -o $@.part $(GTEST_URL)
	$(call sha256,$@.part,$(GTEST_SHA256))
	$(call rename,$@.part,$@)
endif

$(ROMS):
	curl -sSLf -o $@ $(OPENROMS_URL)/$@

build:
	mkdir build

clean:
	$(call rmtree,build)

.DELETE_ON_ERROR:
.PHONY: all clean $(PROGRAMS:%=check-%)
