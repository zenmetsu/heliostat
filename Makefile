# Needs media-libs/libpng, media-libs/tiff and sci-libs/cfitsio.
CXX ?= g++
CXXFLAGS ?= -O3 -pipe
CXXFLAGS += -std=c++20 -Wall -Wextra -pthread $(shell pkg-config --cflags libpng libtiff-4 cfitsio)
LDLIBS = $(shell pkg-config --libs libpng libtiff-4 cfitsio)

heliostat: main.cpp
	$(CXX) $(CXXFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f heliostat

.PHONY: clean
