CXX ?= c++
PACKAGES = libcurl expat zlib jsoncpp
ifneq ($(shell uname -s),Darwin)
PACKAGES += libcrypto
endif
CPPFLAGS += $(shell pkg-config --cflags $(PACKAGES))
OPTIMIZE ?= -O2
CXXFLAGS ?= $(OPTIMIZE)
CXXFLAGS += -std=c++23 -Wall -Wextra -Wpedantic -pthread -MMD -MP
LDLIBS += -pthread $(shell pkg-config --libs $(PACKAGES))
SOURCES := $(wildcard src/*.cpp)
BUILD_DIR ?= build
OBJECTS := $(SOURCES:src/%.cpp=$(BUILD_DIR)/%.o)
ifeq ($(shell uname -s),Darwin)
OBJECTS += $(BUILD_DIR)/macos_spelling.o
LDLIBS += -framework AppKit
$(BUILD_DIR)/macos_spelling.o: src/macos_spelling.mm
	@mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -fobjc-arc -c $< -o $@
endif
.DEFAULT_GOAL := all
PREFIX ?= /usr/local

.PHONY: all clean install test test-report test-desktop-contract
all: $(BUILD_DIR)/site-audit
$(BUILD_DIR)/site-audit: $(OBJECTS)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@
$(BUILD_DIR)/main.o: CPPFLAGS += -DSITE_AUDIT_VERSION='"$(shell cat macos/VERSION)"'
$(BUILD_DIR)/main.o: src/main.cpp macos/VERSION
	@mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
$(BUILD_DIR)/%.o: src/%.cpp
	@mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@
-include $(OBJECTS:.o=.d)

test: all $(BUILD_DIR)/desktop-invariants $(BUILD_DIR)/text-ops-test
	$(BUILD_DIR)/text-ops-test
	$(BUILD_DIR)/desktop-invariants
	SITE_AUDIT_BINARY="$(abspath $(BUILD_DIR)/site-audit)" python3 tests/test_audit.py

test-report: all
	SITE_AUDIT_BINARY="$(abspath $(BUILD_DIR)/site-audit)" python3 tests/test_audit.py \
		AuditTest.test_render_saved_report_offline \
		AuditTest.test_report_summarizes_console_messages_and_rounds_timings \
		AuditTest.test_clean_report_has_no_empty_findings_filters \
		AuditTest.test_asset_preview_hover_focus_and_escape

test-desktop-contract: all $(BUILD_DIR)/desktop-invariants
	$(BUILD_DIR)/desktop-invariants
	SITE_AUDIT_BINARY="$(abspath $(BUILD_DIR)/site-audit)" python3 tests/test_audit.py \
		AuditTest.test_focused_http_retest_skips_discovery \
		AuditTest.test_shared_archive_restores_legacy_mac_and_rejects_damage

$(BUILD_DIR)/text-ops-test: tests/text_ops.cpp src/text_ops.hpp
	@mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CXXFLAGS) $< -o $@

$(BUILD_DIR)/desktop-invariants: desktop/invariants_test.cpp desktop/model.hpp
	@mkdir -p "$(BUILD_DIR)"
	$(CXX) $(CXXFLAGS) $< -o $@

install: all
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 755 $(BUILD_DIR)/site-audit "$(DESTDIR)$(PREFIX)/bin/site-audit"

clean:
	rm -rf "$(BUILD_DIR)"
