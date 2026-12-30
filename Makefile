# Building AXON needs a C compiler, make, and nothing else:
#
#     make                 build/bin/axon, and a link to it for each tool
#     make test            run all tests
#     make install         copy everything below PREFIX (/usr/local)
#     make uninstall       remove it again
#     make dist            an archive for others, build/axon-<version>-<target>.tar.gz
#     make deb, make rpm   packages for Linux distributions, also in build/
#     make pkg             an installer for macOS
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

# such as x86_64-unknown-linux-gnu
TARGET := $(shell echo AXON_TARGET | $(CC) $(FLAGS) -Isrc -include axon.h -x c -E -P - | tail -n 1 | tr -d '" ')
NAME := axon-$(VERSION)-$(TARGET)

SOURCES := $(sort $(wildcard src/*.c))
HEADERS := $(wildcard src/*.h)
LIBRARY := $(shell find lib tools -name '*.ax')
OBJECTS := $(SOURCES:src/%.c=$(BUILD)/obj/%.o)
STAGE1 := $(BUILD)/stage1/axon

.PHONY: all test install uninstall dist deb rpm pkg clean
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
	@echo "built $@ ($(VERSION) for $(TARGET))"

test: all
	$(BUILD)/bin/axon axc test tests

INSTALLED := $(DESTDIR)$(PREFIX)

install: all
	mkdir -p $(INSTALLED)/bin $(INSTALLED)/share/axon/examples
	cp $(BUILD)/bin/axon$(EXE) $(INSTALLED)/bin/.axon.new
	mv $(INSTALLED)/bin/.axon.new $(INSTALLED)/bin/axon$(EXE)
	for tool in $(TOOLS); do cp -Pf $(BUILD)/bin/$$tool$(EXE) $(INSTALLED)/bin/; done
	cp LICENSE README.md CHANGELOG.md $(INSTALLED)/share/axon/
	cp -R docs $(INSTALLED)/share/axon/
	cp examples/*.* $(INSTALLED)/share/axon/examples/

uninstall:
	for tool in axon $(TOOLS); do rm -f $(INSTALLED)/bin/$$tool$(EXE); done
	rm -rf $(INSTALLED)/share/axon

dist: all
	rm -rf $(BUILD)/dist/$(NAME)
	$(MAKE) --no-print-directory install DESTDIR= PREFIX=$(BUILD)/dist/$(NAME)
	AXON_HOME=. $(STAGE1) --unchecked packaging/dist.ax $(BUILD)/dist/$(NAME) $(BUILD)/$(NAME).tar.gz

DEB_ARCH = $(if $(findstring aarch64,$(TARGET)),arm64,amd64)

deb: all
	rm -rf $(BUILD)/deb
	$(MAKE) --no-print-directory install DESTDIR=$(BUILD)/deb PREFIX=/usr
	AXON_HOME=. $(STAGE1) --unchecked packaging/deb.ax $(BUILD)/deb $(DEB_ARCH) $(BUILD)

rpm: all
	rpmbuild -bb --quiet --build-in-place --target $(firstword $(subst -, ,$(TARGET))) \
	    --define "_topdir $(abspath $(BUILD))/rpm" --define "_rpmdir $(abspath $(BUILD))" \
	    --define "_rpmfilename axon-$(VERSION)-$(TARGET).rpm" \
	    --define "axon_version $(VERSION)" --define "axon_build $(BUILD)" packaging/axon.spec
	@echo "built $(BUILD)/$(NAME).rpm"

# Set INSTALLER_IDENTITY to the name of a certificate to sign the installer.
pkg: all
	rm -rf $(BUILD)/pkg
	$(MAKE) --no-print-directory install DESTDIR=$(BUILD)/pkg PREFIX=/usr/local
	pkgbuild --root $(BUILD)/pkg --identifier org.axonproject.axon --version $(VERSION) \
	    --install-location / $(if $(INSTALLER_IDENTITY),--sign "$(INSTALLER_IDENTITY)") $(BUILD)/$(NAME).pkg

clean:
	rm -rf $(BUILD)
