UNAME := $(shell uname -s)
SDK_ROOT ?= third_party/decklink-sdk
VERSION := $(shell sed -n 's/^version = "\(.*\)"/\1/p' Cargo.toml | head -1)
CXXFLAGS ?= -O2 -Wall -Wextra
CPPFLAGS += -isystem "$(SDK_ROOT)/$(SDK_PLATFORM)/include"

ifeq ($(UNAME),Darwin)
SDK_PLATFORM := Mac
LIB := build/libDeckLinkAPI.dylib
SHARED := -dynamiclib -Wl,-install_name,@rpath/libDeckLinkAPI.dylib -framework CoreFoundation
SMOKE_LINK := -Wl,-rpath,@loader_path -framework CoreFoundation
EXPORTS = $(foreach symbol,$(FACTORIES),-Wl$(comma)-exported_symbol$(comma)_$(symbol))
else ifeq ($(UNAME),Linux)
SDK_PLATFORM := Linux
LIB := build/libDeckLinkAPI.so
SHARED := -shared -Wl,-soname,libDeckLinkAPI.so -ldl -lm
EXPORTS := -Wl,--exclude-libs,ALL
SMOKE_LINK := -Wl,-rpath,'$$ORIGIN'
else
$(error This project supports macOS and Linux)
endif

comma := ,
FACTORIES := CreateDeckLinkIteratorInstance CreateDeckLinkIteratorInstance_0004 \
             CreateDeckLinkAPIInformationInstance CreateDeckLinkAPIInformationInstance_0001 \
             CreateDeckLinkDiscoveryInstance CreateDeckLinkDiscoveryInstance_0003

BRIDGE := bridge/device.cpp bridge/input.cpp bridge/output.cpp
RUST_LIB := target/release/libvirtual_decklink.a

.PHONY: all test
all: $(LIB)

$(RUST_LIB): Cargo.toml src/lib.rs
	cargo build --release

$(LIB): $(BRIDGE) bridge/common.hpp $(RUST_LIB) Makefile
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -fPIC -fvisibility=hidden -pthread $(BRIDGE) $(RUST_LIB) $(SHARED) $(EXPORTS) -o "$@"

build/smoke: tests/smoke.cpp bridge/common.hpp $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -Ibridge "$<" -Lbuild -lDeckLinkAPI $(SMOKE_LINK) -o "$@"

test: build/smoke
	@dir=$$(mktemp -d); trap 'rm -rf "$$dir"' EXIT; DECKLINK_EMU_OUTPUT="$$dir" ./build/smoke

# FFmpeg includes this source file directly. Staging a stub leaves the SDK
# intact and makes the linker resolve the factory functions from the emulator.
.PHONY: ffmpeg-sdk
ffmpeg-sdk: $(LIB)
	@mkdir -p build/ffmpeg-sdk
	cp -R "$(SDK_ROOT)/$(SDK_PLATFORM)/include/." build/ffmpeg-sdk/
	@printf '%s\n' '// DeckLink factories are supplied by libDeckLinkAPI.' > build/ffmpeg-sdk/DeckLinkAPIDispatch.cpp

ifeq ($(SDK_PLATFORM),Mac)
	@printf '%s\n' '' '#ifndef IID_IUnknown' '#define IID_IUnknown CFUUIDGetUUIDBytes(IUnknownUUID)' '#endif' >> build/ffmpeg-sdk/DeckLinkAPI.h
endif

ifeq ($(SDK_PLATFORM),Mac)
FRAMEWORK := build/DeckLinkAPI.framework
FRAMEWORK_VERSION := $(FRAMEWORK)/Versions/A

.PHONY: framework test-framework pkg uninstall-pkg
framework: $(FRAMEWORK_VERSION)/DeckLinkAPI

$(FRAMEWORK_VERSION)/DeckLinkAPI: $(LIB) bridge/FrameworkInfo.plist
	@mkdir -p "$(FRAMEWORK_VERSION)/Resources"
	cp bridge/FrameworkInfo.plist "$(FRAMEWORK_VERSION)/Resources/Info.plist"
	cp "$(LIB)" "$@"
	install_name_tool -id @rpath/DeckLinkAPI.framework/Versions/A/DeckLinkAPI "$@"
	ln -sfn A "$(FRAMEWORK)/Versions/Current"
	ln -sfn Versions/Current/DeckLinkAPI "$(FRAMEWORK)/DeckLinkAPI"
	ln -sfn Versions/Current/Resources "$(FRAMEWORK)/Resources"
	codesign --force --sign - "$(FRAMEWORK)"

build/framework-smoke: tests/framework-smoke.cpp bridge/common.hpp Makefile
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -Ibridge "$<" -framework CoreFoundation -o "$@"

test-framework: framework build/framework-smoke
	codesign --verify --strict "$(FRAMEWORK)"
	./build/framework-smoke "$(abspath $(FRAMEWORK))"

# Signing and notarization are optional and controlled by the APPLE_* variables
# described in scripts/package-macos.sh. Without them the package is unsigned.
pkg: framework
	VERSION="$(VERSION)" ./scripts/package-macos.sh

uninstall-pkg:
	sudo /usr/local/share/virtual-decklink/uninstall.sh
endif
