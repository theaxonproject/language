# Building AXON needs a C compiler, make, and nothing else:
#
#     make                 build/bin/axon, and a link to it for each tool
#     make test            run all tests
#     make install         copy everything below PREFIX (/usr/local)
#     make dist            an archive for others, build/axon-<version>-<target>.tar.gz
#
# The build has two stages. The first one makes an interpreter that reads its
# library from lib/. This interpreter runs tools/embed.ax, which turns lib/ and
# tools/ into a C file, and the second stage puts everything into one
# executable.
#
# For another system, name the compiler for it, and one for this system:
#
#     make CC=aarch64-linux-gnu-gcc HOSTCC=gcc BUILD=build-arm

PREFIX ?= /usr/local
DESTDIR ?=
BUILD ?= build
CC ?= cc
HOSTCC ?= $(CC)
OPT ?= -O2
STRIP ?= -s

VERSION := $(shell sed -n 's/^.define AXON_VERSION "\(.*\)"/\1/p' src/axon.h)
MACHINE := $(shell $(CC) -dumpmachine)
TOOLS := axc axfmt axlint axbuild axpkg axls axrepl axup

FLAGS := -std=c11 -D_GNU_SOURCE $(OPT) -Wall -Wextra $(CFLAGS)
ifneq ($(findstring mingw,$(MACHINE)),)
EXE := .exe
LIBS := -lws2_32 -ladvapi32 -static -Wl,--stack,67108864
else ifneq ($(findstring darwin,$(MACHINE)),)
STRIP :=
else
LIBS := -lm -ldl
endif

SOURCES := $(sort $(wildcard src/*.c))
HEADERS := $(wildcard src/*.h)
LIBRARY := $(shell find lib tools -name '*.ax')
OBJECTS := $(SOURCES:src/%.c=$(BUILD)/obj/%.o)
STAGE1 := $(BUILD)/stage1/axon

.PHONY: all test examples install uninstall dist clean
all: $(BUILD)/bin/axon$(EXE)

$(BUILD)/obj/%.o: src/%.c $(HEADERS)
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c $< -o $@

ifeq ($(HOSTCC),$(CC))
$(STAGE1): $(OBJECTS)
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -DAXON_STAGE1 src/main.c $(filter-out %/main.o,$^) -o $@ $(LDFLAGS) $(LIBS)
else
$(STAGE1): $(SOURCES) $(HEADERS)
	@mkdir -p $(@D)
	$(HOSTCC) -std=c11 -D_GNU_SOURCE -O1 -DAXON_STAGE1 $(SOURCES) -o $@ -lm -ldl
endif

$(BUILD)/embedded.c: $(STAGE1) $(LIBRARY)
	AXON_HOME=. $(STAGE1) --unchecked tools/embed.ax $@

$(BUILD)/bin/axon$(EXE): $(OBJECTS) $(BUILD)/embedded.c
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -Isrc $^ -o $@ $(STRIP) $(LDFLAGS) $(LIBS)
	@for tool in $(TOOLS); do \
	    rm -f $(@D)/$$tool$(EXE); \
	    if [ -z "$(EXE)" ]; then ln -s axon $(@D)/$$tool; else cp $@ $(@D)/$$tool$(EXE); fi; \
	done
	@echo "built $@ ($(VERSION) for $(MACHINE))"

test: all
	$(BUILD)/bin/axon axc test tests

clean:
	rm -rf $(BUILD)
