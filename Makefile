GTEST_COLOR ?= yes
export GTEST_COLOR

CMAKE ?= cmake
CMAKE_ARGS ?= -Wno-dev

NUM_CPU ?= $(shell sysctl -n hw.logicalcpu 2>/dev/null || echo 1)

CODESIGN_ID ?= $(shell security find-identity -v -p codesigning 2>/dev/null | \
	grep 'Apple Development' | head -1 | awk '{print $$2}')

all: release

# Release build
.PHONY: check-driver-signing
check-driver-signing:
	@VALID_IDENTITY="$$(security find-identity -v -p codesigning 2>/dev/null | grep -F "$(CODESIGN_ID)" || true)"; \
	if [ -z "$(CODESIGN_ID)" ] || [ -z "$$VALID_IDENTITY" ]; then \
		echo "Error: CODESIGN_ID must name a valid code-signing identity."; \
		echo "Renew or install the Apple Development certificate, then rerun make."; \
		security find-identity -p codesigning 2>/dev/null || true; \
		exit 1; \
	fi

release_cmake: check-driver-signing
	mkdir -p build/ProxyAudio/Release
	cd build/ProxyAudio/Release && $(CMAKE) $(CMAKE_ARGS) \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_INSTALL_PREFIX=/ \
		-DCODESIGN_ID=$(CODESIGN_ID) \
		../../../src

release: release_cmake
	cd build/ProxyAudio/Release && make -j$(NUM_CPU)
	python3 script/merge_compile_commands.py compile_commands.json \
		build/ProxyAudio/Release/compile_commands.json \
		build/ProxyAudio/Release/libASPL-build/compile_commands.json
	python3 script/fix_compile_commands_paths.py compile_commands.json .
	bash script/writeLatestBuildLink.sh Release

# Debug build
debug_cmake: check-driver-signing
	mkdir -p build/ProxyAudio/Debug
	cd build/ProxyAudio/Debug && $(CMAKE) $(CMAKE_ARGS) \
		-DCMAKE_BUILD_TYPE=Debug \
		-DCODESIGN_ID=$(CODESIGN_ID) \
		../../../src

debug: debug_cmake
	cd build/ProxyAudio/Debug && make -j$(NUM_CPU)
	python3 script/merge_compile_commands.py compile_commands.json \
		build/ProxyAudio/Debug/compile_commands.json \
		build/ProxyAudio/Debug/libASPL-build/compile_commands.json
	python3 script/fix_compile_commands_paths.py compile_commands.json .
	bash script/writeLatestBuildLink.sh Debug

# Deterministic unit tests. Building this target does not build, sign, install,
# or load the HAL driver bundle.
.PHONY: test test_cmake
test_cmake:
	mkdir -p build/ProxyAudio/Test
	cd build/ProxyAudio/Test && $(CMAKE) $(CMAKE_ARGS) \
		-DCMAKE_BUILD_TYPE=Debug \
		-DBUILD_TESTING=ON \
		-DCODESIGN_ID= \
		../../../src

test: test_cmake
	$(CMAKE) --build build/ProxyAudio/Test --target proxy_audio_tests -j$(NUM_CPU)
	ctest --test-dir build/ProxyAudio/Test --output-on-failure --verbose

# Clean build artifacts
clean:
	rm -rf build
	rm -rf html
	rm -f compile_commands.json

# Install using the latest build symlink
.PHONY: install
install:
	bash script/install.sh

# Uninstall
.PHONY: uninstall
uninstall:
	bash script/uninstall.sh

# Manager app
.PHONY: app app-clean
APP_NAME = ProxyAudioManager
APP_BUNDLE = build/$(APP_NAME).app
APP_ICONSET = build/$(APP_NAME).iconset
APP_VERSION = $(shell tr -d '\n' < VERSION)
DRIVER_VERSION = $(shell /usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' build/latest/Contents/Info.plist 2>/dev/null)
APP_SOURCES = $(wildcard app/*.swift)
APP_PRIVILEGED_OBJECT = build/privileged_command.o
SWIFTC_FLAGS = -sdk $(shell xcrun --show-sdk-path) \
	-target $(shell uname -m)-apple-macos13.0 \
	-framework SwiftUI -framework CoreAudio -framework Security

app: check-driver-signing
	@test -L build/latest || { echo "Error: build/latest not found. Run 'make release' or 'make debug' first."; exit 1; }
	@codesign --verify --strict build/latest >/dev/null 2>&1 || { echo "Error: build/latest has an invalid code signature. Rebuild the driver."; exit 1; }
	@codesign -dv --verbose=4 build/latest 2>&1 | grep -q '^Authority=' || { echo "Error: build/latest lacks a certificate-backed CMS signature. Rebuild with a valid Apple Development identity."; exit 1; }
	@test "$(APP_VERSION)" = "$(DRIVER_VERSION)" || { echo "Error: bundled driver version $(DRIVER_VERSION) does not match app version $(APP_VERSION). Rebuild the driver first."; exit 1; }
	mkdir -p "$(APP_BUNDLE)/Contents/MacOS"
	mkdir -p "$(APP_BUNDLE)/Contents/Resources"
	rm -rf "$(APP_ICONSET)"
	mkdir -p "$(APP_ICONSET)"
	swift script/create_app_iconset.swift app/ProxyAudioIcon.png "$(APP_ICONSET)"
	python3 script/create_icns.py "$(APP_ICONSET)" "$(APP_BUNDLE)/Contents/Resources/AppIcon.icns"
	clang -target $(shell uname -m)-apple-macos13.0 -c app/privileged_command.c -o "$(APP_PRIVILEGED_OBJECT)"
	swiftc $(SWIFTC_FLAGS) -o "$(APP_BUNDLE)/Contents/MacOS/$(APP_NAME)" $(APP_SOURCES) "$(APP_PRIVILEGED_OBJECT)"
	cp app/Info.plist "$(APP_BUNDLE)/Contents/Info.plist"
	cp -RL build/latest "$(APP_BUNDLE)/Contents/Resources/ProxyAudio.driver"
	/usr/libexec/PlistBuddy -c "Set :CFBundleShortVersionString $(APP_VERSION)" "$(APP_BUNDLE)/Contents/Info.plist"
	/usr/libexec/PlistBuddy -c "Set :CFBundleVersion $(APP_VERSION)" "$(APP_BUNDLE)/Contents/Info.plist"
ifneq ($(CODESIGN_ID),)
	codesign --force --deep -s "$(CODESIGN_ID)" "$(APP_BUNDLE)"
endif
	@echo "Built $(APP_BUNDLE)"

app-clean:
	rm -rf "$(APP_BUNDLE)"

# Code formatting
fmt:
	find . -type f -name '*.[ch]pp' -not -name '*.g.*' \
		| xargs clang-format --verbose -i

# Markdown utilities
md:
	markdown-toc --maxdepth 2 --bullets=- -i README.md
	md-authors --format classic --append AUTHORS.md
