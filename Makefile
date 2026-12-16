VERSION   ?= 0.2.2
BUILD     ?= build
MIN_MACOS ?= 14.0

CC       = clang
WARN     = -Wall -Wextra -Wshadow -Werror
RELEASE  = -O3 -flto
CFLAGS  ?= $(RELEASE)
BASE     = $(WARN) -std=gnu17 -arch arm64 -mcpu=apple-m1 -mmacosx-version-min=$(MIN_MACOS) \
           -Isrc/common -Isrc/plugin -Isrc/helper -DDV_VERSION='"$(VERSION)"'
ALL_C    = $(CFLAGS) $(BASE)
CF       = -framework CoreFoundation
CA       = -framework CoreAudio

COMMON   = src/common/dv_dsp.c src/common/dv_shm.c src/common/dv_volume.c src/common/dv_proto.c
PLUGIN   = src/plugin/plugin.c src/plugin/link.c
HELPER   = src/helper/relay.c src/helper/output.c src/helper/server.c
HEADERS  = $(wildcard src/*/*.h) $(wildcard tests/*.h) $(wildcard bench/*.h)

DRIVER   = $(BUILD)/DACVolume.driver
BINARY   = $(DRIVER)/Contents/MacOS/DACVolume
TESTS    = test_core test_link test_plugin test_relay test_output test_main test_system
TEST_BIN = $(TESTS:%=$(BUILD)/tests/%)

.PHONY: all test sanitize coverage bench test-hw pkg
all: $(BINARY)

# Always an optimised build, whatever CFLAGS the tests use.
$(BINARY): $(COMMON) $(PLUGIN) $(HELPER) src/helper/main.c $(HEADERS) src/plugin/Info.plist Makefile
	mkdir -p $(DRIVER)/Contents/MacOS
	sed 's/@VERSION@/$(VERSION)/g' src/plugin/Info.plist > $(DRIVER)/Contents/Info.plist
	plutil -lint -s $(DRIVER)/Contents/Info.plist
	$(CC) $(RELEASE) $(BASE) -fvisibility=hidden $(COMMON) $(HELPER) src/helper/main.c $(CF) $(CA) -Wl,-dead_strip \
	  -o $(DRIVER)/Contents/MacOS/dac-volume-helper
	$(CC) $(RELEASE) $(BASE) -fvisibility=hidden -bundle $(COMMON) $(PLUGIN) $(CF) -Wl,-dead_strip -o $@
	codesign -s - -f --options runtime -i com.alexbabintsev.dacvolume.helper $(DRIVER)/Contents/MacOS/dac-volume-helper
	codesign -s - -f $(DRIVER)

# Tests replace Core Audio, the plug-in host and the clock, so they need no hardware.
$(BUILD)/tests/test_core: tests/test_core.c $(COMMON)
$(BUILD)/tests/test_link: tests/test_link.c src/plugin/link.c $(COMMON)
$(BUILD)/tests/test_plugin: tests/test_plugin.c tests/fake_host.c src/plugin/plugin.c $(COMMON)
$(BUILD)/tests/test_relay: tests/test_relay.c src/helper/relay.c $(COMMON)
$(BUILD)/tests/test_output: tests/test_output.c tests/fake_hal.c src/helper/output.c src/helper/relay.c $(COMMON)
$(BUILD)/tests/test_main: tests/test_main.c src/helper/main.c
$(BUILD)/tests/test_system: tests/test_system.c tests/fake_host.c tests/fake_hal.c $(PLUGIN) $(HELPER) $(COMMON)
$(BUILD)/tests/test_main: EXTRA = -Dmain=helper_main

$(TEST_BIN): $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(ALL_C) $(EXTRA) -Itests -Wno-nonnull $(filter %.c,$^) $(CF) -o $@

$(BUILD)/tests/test_bundle: tests/test_bundle.c tests/test.h Makefile
	@mkdir -p $(@D)
	$(CC) $(WARN) -std=gnu17 -Itests $< $(CF) -o $@

test: $(TEST_BIN) $(BUILD)/tests/test_bundle $(BINARY)
	@set -e; for t in $(TESTS); do \
	  echo "$$t"; LLVM_PROFILE_FILE="$(BUILD)/tests/$$t.profraw" "$(BUILD)/tests/$$t"; \
	done
	@echo test_bundle; $(BUILD)/tests/test_bundle $(DRIVER)
	@echo "all tests passed"

sanitize:
	$(MAKE) test BUILD=$(BUILD)/asan CFLAGS="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all"
	TSAN_OPTIONS=suppressions=$(abspath tests/tsan.supp) $(MAKE) test BUILD=$(BUILD)/tsan CFLAGS="-O1 -g -fsanitize=thread"

COV = $(BUILD)/coverage
coverage:
	$(MAKE) test BUILD=$(COV) CFLAGS="-O0 -g -fprofile-instr-generate -fcoverage-mapping"
	xcrun llvm-profdata merge -o $(COV)/all.profdata $(TESTS:%=$(COV)/tests/%.profraw)
	xcrun llvm-cov report $(COV)/tests/test_core $(TESTS:%=-object $(COV)/tests/%) \
	  -instr-profile=$(COV)/all.profdata -ignore-filename-regex=tests/

bench: $(BUILD)/bench
	$(BUILD)/bench
$(BUILD)/bench: bench/bench.c bench/kernels_neon.c bench/kernels_asm.S $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) -O3 $(BASE) -Ibench $(filter %.c %.S,$^) $(CF) -o $@

# Plays digital silence on the first suitable USB DAC and measures timing.
test-hw: $(BUILD)/tests/test_hw
	$(BUILD)/tests/test_hw
$(BUILD)/tests/test_hw: tests/test_hw.c tests/fake_host.c src/plugin/link.c $(HELPER) $(COMMON) $(HEADERS) Makefile
	@mkdir -p $(@D)
	$(CC) $(ALL_C) -Itests -Wno-nonnull $(filter %.c,$^) $(CF) $(CA) -o $@

# Installer package and the matching Homebrew cask.
PKG  = $(BUILD)/dac-volume-$(VERSION).pkg
CASK = $(BUILD)/dac-volume.rb
ROOT = $(BUILD)/root-$(VERSION)
pkg: $(CASK)
$(PKG): $(BINARY) $(wildcard packaging/*.plist packaging/scripts/*)
	plutil -lint -s packaging/component.plist packaging/com.alexbabintsev.dacvolume.helper.plist
	mkdir -p $(ROOT)/Library/Audio/Plug-Ins/HAL $(ROOT)/Library/LaunchDaemons
	ditto $(DRIVER) $(ROOT)/Library/Audio/Plug-Ins/HAL/DACVolume.driver
	install -m 644 packaging/com.alexbabintsev.dacvolume.helper.plist $(ROOT)/Library/LaunchDaemons/
	pkgbuild --root $(ROOT) --component-plist packaging/component.plist --scripts packaging/scripts \
	  --identifier com.alexbabintsev.dacvolume --version $(VERSION) --ownership recommended \
	  --min-os-version $(MIN_MACOS) $@
$(CASK): $(PKG) packaging/dac-volume.rb.in
	sed -e 's/@VERSION@/$(VERSION)/' -e "s/@SHA256@/$$(shasum -a 256 $(PKG) | cut -d' ' -f1)/" \
	  packaging/dac-volume.rb.in > $@
