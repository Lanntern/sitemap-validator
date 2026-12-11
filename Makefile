CXX ?= c++
PACKAGES = libcurl expat zlib jsoncpp
CPPFLAGS += $(shell pkg-config --cflags $(PACKAGES))
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++23 -Wall -Wextra -Wpedantic -pthread -MMD -MP
LDLIBS += -pthread $(shell pkg-config --libs $(PACKAGES))
SOURCES := $(wildcard src/*.cpp)
OBJECTS := $(SOURCES:src/%.cpp=build/%.o)
PREFIX ?= /usr/local

.PHONY: all clean install test
all: build/site-audit
build/site-audit: $(OBJECTS)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@
build/%.o: src/%.cpp
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
-include $(OBJECTS:.o=.d)

test: all build/desktop-invariants
	build/desktop-invariants
	python3 tests/test_audit.py

build/desktop-invariants: desktop/invariants_test.cpp desktop/model.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) $< -o $@

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 build/site-audit "$(DESTDIR)$(PREFIX)/bin/site-audit"

clean:
	rm -rf build
