# The machine, the PlayStation renderer and the reference renderer, on the host.
PROGRAMS := run listen

MACHINE     := ../c64/c64.cpp ../c64/sid.cpp
SRCS_run    := run.cpp gpu.cpp vicref.cpp ../c64/render.cpp $(MACHINE)
DEFS_run    := -DC64_REF -Istub
SRCS_listen := listen.cpp $(MACHINE)
DEFS_listen := $(DEFS_run) -DC64_HOST_ONLY

include ../mk/host.mk

all: $(ROMS)
