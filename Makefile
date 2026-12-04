UNAME := $(shell uname -s)
SDK_ROOT ?= third_party/decklink-sdk
VERSION := $(shell cat VERSION)
CXXFLAGS ?= -O2 -Wall -Wextra
CPPFLAGS += -isystem "$(SDK_ROOT)/$(SDK_PLATFORM)/include"

ifeq ($(UNAME),Darwin)
SDK_PLATFORM := Mac
LIB := build/libDeckLinkAPI.dylib
SHARED := -dynamiclib -Wl,-install_name,@rpath/libDeckLinkAPI.dylib -framework CoreFoundation -framework CoreVideo
SMOKE_LINK := -Wl,-rpath,@loader_path -framework CoreFoundation -framework CoreVideo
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

BRIDGE := bridge/device.cpp bridge/input.cpp bridge/output.cpp bridge/media.cpp bridge/sink.cpp
HEADERS := bridge/common.hpp bridge/media.hpp bridge/sink.hpp ipc/ipc.hpp

.PHONY: all test
all: $(LIB)

# SDL is linked statically; platform system libraries remain dynamic.
PLAYER_CMAKE_FLAGS ?=
PLAYER_JOBS ?= 2
.PHONY: player
player:
	cmake -S player -B build/player -DCMAKE_BUILD_TYPE=Release $(PLAYER_CMAKE_FLAGS)
	cmake --build build/player --parallel "$(PLAYER_JOBS)"

build/player-producer: tests/player_producer.cpp bridge/media.cpp bridge/media.hpp ipc/ipc.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -std=c++17 -pthread "$<" bridge/media.cpp -o "$@"

.PHONY: test-player
test-player: player build/player-producer
	python3 tests/player_test.py build/virtual-decklink build/player-producer

$(LIB): $(BRIDGE) $(HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -fPIC -fvisibility=hidden -pthread $(BRIDGE) $(SHARED) $(EXPORTS) -o "$@"

build/smoke: tests/smoke.cpp $(HEADERS) $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -Ibridge "$<" -Lbuild -lDeckLinkAPI $(SMOKE_LINK) -o "$@"

build/media-test: tests/media_test.cpp bridge/media.cpp bridge/media.hpp ipc/ipc.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -std=c++17 -Ibridge "$<" bridge/media.cpp -o "$@"

build/ipc-failure-test: tests/ipc_failure_test.cpp ipc/ipc.hpp
	@mkdir -p build
	$(CXX) $(CXXFLAGS) -std=c++17 "$<" -o "$@"

build/rates-test: tests/rates.cpp bridge/media.cpp $(HEADERS) $(LIB)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -Ibridge "$<" bridge/media.cpp -Lbuild -lDeckLinkAPI $(SMOKE_LINK) -o "$@"

test: build/media-test build/smoke build/ipc-failure-test build/rates-test
	./build/media-test
	./build/ipc-failure-test
	./build/smoke
	./build/rates-test

# FFmpeg includes this source file directly. Staging a stub leaves the SDK
# intact and makes the linker resolve the factory functions from the emulator.
.PHONY: ffmpeg-sdk
ffmpeg-sdk: $(LIB)
	@mkdir -p build/ffmpeg-sdk
	cp -R "$(SDK_ROOT)/$(SDK_PLATFORM)/include/." build/ffmpeg-sdk/
	@printf '%s\n' '// DeckLink factories are supplied by libDeckLinkAPI.' > build/ffmpeg-sdk/DeckLinkAPIDispatch.cpp

ifeq ($(SDK_PLATFORM),Linux)
.PHONY: deb rpm
deb: $(LIB) player
	python3 scripts/package-linux.py deb
rpm: $(LIB) player
	python3 scripts/package-linux.py rpm
endif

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

build/framework-smoke: tests/framework-smoke.cpp $(HEADERS) Makefile
	@mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -std=c++17 -pthread -Ibridge "$<" -framework CoreFoundation -o "$@"

test-framework: framework build/framework-smoke
	codesign --verify --strict "$(FRAMEWORK)"
	./build/framework-smoke "$(abspath $(FRAMEWORK))"

# Signing and notarization are optional and controlled by the APPLE_* variables
# described in scripts/package-macos.sh. Without them the package is unsigned.
pkg: framework player
	VERSION="$(VERSION)" ./scripts/package-macos.sh

.PHONY: test-pkg
test-pkg: pkg
	python3 tests/package_test.py "build/virtual-decklink-$(VERSION).pkg"

uninstall-pkg:
	sudo /usr/local/share/virtual-decklink/uninstall.sh
endif
