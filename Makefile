# heliostat needs a C++20 compiler, pkg-config, and the development files for
# libpng, libtiff and cfitsio. See README.md for each platform's packages.
#
#   make                      build ./heliostat
#   make install              install to $(PREFIX)/bin (default /usr/local)
#   make PREFIX=~/.local install
#   make check                run the program once to check it starts
CXX ?= g++
PKG_CONFIG ?= pkg-config
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin

LIBS = libpng libtiff-4 cfitsio
CXXFLAGS ?= -O3 -pipe
CXXFLAGS += -std=c++20 -Wall -Wextra -pthread

EXE := heliostat$(if $(filter Windows_NT,$(OS)),.exe)

# Fail early with a readable message instead of a wall of missing-header errors.
ifeq ($(filter clean,$(MAKECMDGOALS)),)
  ifeq ($(shell command -v $(PKG_CONFIG) 2>/dev/null),)
    $(error pkg-config not found; install it, or set PKG_CONFIG=... (see README.md))
  endif
  MISSING := $(strip $(foreach l,$(LIBS),$(if $(shell $(PKG_CONFIG) --exists $(l) && echo y),,$(l))))
  ifneq ($(MISSING),)
    $(error missing development files for: $(MISSING) (see README.md for package names))
  endif
  CXXFLAGS += $(shell $(PKG_CONFIG) --cflags $(LIBS))
  LDLIBS = $(shell $(PKG_CONFIG) --libs $(LIBS))
endif

$(EXE): main.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

install: $(EXE)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(EXE) $(DESTDIR)$(BINDIR)/

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(EXE)

check: $(EXE)
	./$(EXE) --help > /dev/null && echo "heliostat runs"

clean:
	rm -f heliostat heliostat.exe

.PHONY: install uninstall check clean
