# Lube Container (lcontainer) - Native Windows Containers & VMs in Lube + Pure C99/ObjC
VERSION  := 0.1.1
LUBE_DIR ?= /Volumes/1tb_External/dev/lube
LUBE      = $(LUBE_DIR)/lube$(EXE)
CC       ?= cc
CFLAGS   ?= -O2 -std=c99 -Wall -Wextra -Wno-unused-parameter -pedantic -Werror
OBJCFLAGS ?= -O2 -Wall -Wextra -Wno-unused-parameter -Werror -fobjc-arc

APP_BUNDLE ?= /Applications/Lube Container.app
LSREGISTER := /System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
REQ_PLUGINS := fs net sys lcontainer_os
ENTITLEMENTS := resources/entitlements.plist

UNAME := $(shell uname -s 2>/dev/null)
ARCH  := $(shell uname -m 2>/dev/null)
EXE   :=

ifeq ($(UNAME),Darwin)
  ARCH_FLAGS   ?= -arch arm64 -arch x86_64
  CFLAGS       += -fblocks $(ARCH_FLAGS)
  OBJCFLAGS    += $(ARCH_FLAGS)
  PLUGIN_EXT   := .dylib
  PLUGIN_FLAGS := -dynamiclib -Wl,-undefined,dynamic_lookup $(ARCH_FLAGS)
  OS_LIBS      := -lpthread -framework AppKit -framework WebKit -framework Foundation -framework CoreGraphics -framework QuartzCore -framework IOSurface -framework Virtualization
  PLUGIN_OBJS  := build_obj/lcontainer_os.o build_obj/lc_disk.o build_obj/vz_darwin.o
else ifneq (,$(filter MINGW% MSYS% CYGWIN%,$(UNAME)))
  EXE          := .exe
  PLUGIN_EXT   := .dll
  PLUGIN_FLAGS := -shared -static-libgcc
  OS_LIBS      := -lws2_32 -lpthread
  PLUGIN_OBJS  := build_obj/lcontainer_os.o build_obj/lc_disk.o
else
  CFLAGS       += -fPIC -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L
  PLUGIN_EXT   := .so
  PLUGIN_FLAGS := -shared -fPIC
  OS_LIBS      := -lpthread -lm -ldl
  PLUGIN_OBJS  := build_obj/lcontainer_os.o build_obj/lc_disk.o
endif

.PHONY: all plugin sync-plugins build app dist install uninstall hot test clean

all: plugin sync-plugins build

plugins:
	mkdir -p plugins

build_obj:
	mkdir -p build_obj

sync-plugins: | plugins
	@for name in fs net sys; do \
		if [ -f "$(LUBE_DIR)/plugins/$${name}$(PLUGIN_EXT)" ]; then \
			cp -f "$(LUBE_DIR)/plugins/$${name}$(PLUGIN_EXT)" plugins/; \
		fi; \
	done

build_obj/lcontainer_os.o: src/c/lcontainer_os.c src/c/lcontainer_os.h | build_obj
	$(CC) $(CFLAGS) -I$(LUBE_DIR)/src -c $< -o $@

build_obj/lc_disk.o: src/c/lc_disk.c src/c/lcontainer_os.h | build_obj
	$(CC) $(CFLAGS) -I$(LUBE_DIR)/src -c $< -o $@

build_obj/vz_darwin.o: src/c/vz_darwin.m src/c/lcontainer_os.h | build_obj
	$(CC) $(OBJCFLAGS) -I$(LUBE_DIR)/src -c $< -o $@

plugin: plugins/lcontainer_os$(PLUGIN_EXT)

plugins/lcontainer_os$(PLUGIN_EXT): $(PLUGIN_OBJS) | plugins
	$(CC) $(PLUGIN_FLAGS) -o $@ $(PLUGIN_OBJS) $(OS_LIBS)

build: plugin sync-plugins
	rm -rf .build_plugins && mkdir -p .build_plugins
	cp -f plugins/*$(PLUGIN_EXT) .build_plugins/
	rm -f plugins/lcontainer_os$(PLUGIN_EXT)
	LUBE_PLUGINS=".build_plugins" LUBE_SRC="$(LUBE_DIR)/src" $(LUBE) --build --small src/main.lube -o lcontainer$(EXE)
	cp -f .build_plugins/lcontainer_os$(PLUGIN_EXT) plugins/
	rm -rf .build_plugins
	chmod +x lcontainer$(EXE)
ifeq ($(UNAME),Darwin)
	codesign --force --sign - --entitlements "$(ENTITLEMENTS)" lcontainer
endif

app: build
ifeq ($(UNAME),Darwin)
	rm -rf "$(APP_BUNDLE)"
	mkdir -p "$(APP_BUNDLE)/Contents/MacOS"
	mkdir -p "$(APP_BUNDLE)/Contents/lib/lube/plugins"
	mkdir -p "$(APP_BUNDLE)/Contents/Resources/app/bin"
	cp -f lcontainer "$(APP_BUNDLE)/Contents/MacOS/LubeContainer"
	chmod +x "$(APP_BUNDLE)/Contents/MacOS/LubeContainer"
	@for name in $(REQ_PLUGINS); do \
		cp -f "plugins/$${name}$(PLUGIN_EXT)" "$(APP_BUNDLE)/Contents/lib/lube/plugins/"; \
	done
	if [ -f resources/LubeContainer.icns ]; then cp -f resources/LubeContainer.icns "$(APP_BUNDLE)/Contents/Resources/LubeContainer.icns"; fi
	rsync -a --delete ui "$(APP_BUNDLE)/Contents/Resources/app/"
	if [ -d resources ]; then rsync -a --delete --exclude='*.icns' resources "$(APP_BUNDLE)/Contents/Resources/app/" && ln -sf ../../LubeContainer.icns "$(APP_BUNDLE)/Contents/Resources/app/resources/LubeContainer.icns"; fi
	@printf '%s\n' \
		'#!/bin/sh' \
		'set -e' \
		'SELF="$$0"' \
		'if [ -L "$$SELF" ]; then SELF="$$(readlink "$$SELF")"; fi' \
		'BIN_DIR="$$(CDPATH= cd -- "$$(dirname -- "$$SELF")" && pwd)"' \
		'APP_RES="$$(CDPATH= cd -- "$$BIN_DIR/.." && pwd)"' \
		'APP_BIN="$$(CDPATH= cd -- "$$APP_RES/../../MacOS" && pwd)/LubeContainer"' \
		'if [ -z "$$LCONTAINER_BUNDLE_APP" ]; then' \
		'  export LCONTAINER_BUNDLE_APP="$$APP_RES"' \
		'fi' \
		'if [ "$$#" -gt 0 ]; then' \
		'  exec "$$APP_BIN" "$$@"' \
		'fi' \
		'nohup "$$APP_BIN" </dev/null >/dev/null 2>&1 &' \
		'exit 0' \
		> "$(APP_BUNDLE)/Contents/Resources/app/bin/lcontainer"
	chmod +x "$(APP_BUNDLE)/Contents/Resources/app/bin/lcontainer"
	@printf '%s\n' \
		'<?xml version="1.0" encoding="UTF-8"?>' \
		'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
		'<plist version="1.0">' \
		'<dict>' \
		'  <key>CFBundleDevelopmentRegion</key><string>en</string>' \
		'  <key>CFBundleDisplayName</key><string>Lube Container</string>' \
		'  <key>CFBundleName</key><string>Lube Container</string>' \
		'  <key>CFBundleExecutable</key><string>LubeContainer</string>' \
		'  <key>CFBundleIconFile</key><string>LubeContainer</string>' \
		'  <key>CFBundleIdentifier</key><string>dev.lube.container</string>' \
		'  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>' \
		'  <key>CFBundlePackageType</key><string>APPL</string>' \
		'  <key>CFBundleShortVersionString</key><string>$(VERSION)</string>' \
		'  <key>CFBundleVersion</key><string>$(VERSION)</string>' \
		'  <key>LSMinimumSystemVersion</key><string>13.0</string>' \
		'  <key>NSHighResolutionCapable</key><true/>' \
		'  <key>NSSupportsAutomaticGraphicsSwitching</key><true/>' \
		'  <key>NSAppTransportSecurity</key><dict><key>NSAllowsArbitraryLoads</key><true/></dict>' \
		'  <key>NSLocalNetworkUsageDescription</key><string>Lube Container connects to the Windows guest agent and exposes forwarded ports on localhost.</string>' \
		'  <key>NSDownloadsFolderUsageDescription</key><string>Lube Container imports Windows ISOs and mounts shared folders from Downloads.</string>' \
		'  <key>NSDocumentsFolderUsageDescription</key><string>Lube Container mounts shared project folders into Windows containers.</string>' \
		'</dict>' \
		'</plist>' \
		> "$(APP_BUNDLE)/Contents/Info.plist"
	@codesign --force --sign - "$(APP_BUNDLE)/Contents/lib/lube/plugins/"*$(PLUGIN_EXT)
	@codesign --force --deep --sign - --entitlements "$(ENTITLEMENTS)" --identifier dev.lube.container "$(APP_BUNDLE)"
	touch "$(APP_BUNDLE)"
	@if [ -x "$(LSREGISTER)" ]; then "$(LSREGISTER)" -f "$(APP_BUNDLE)" >/dev/null 2>&1 || true; fi
endif

install: build app
	@mkdir -p "$(HOME)/.local/bin"
	ln -sf "$(APP_BUNDLE)/Contents/Resources/app/bin/lcontainer" "$(HOME)/.local/bin/lcontainer"
	@if [ -d "$(HOME)/.lube/bin" ] && [ -w "$(HOME)/.lube/bin" ]; then \
		ln -sf "$(APP_BUNDLE)/Contents/Resources/app/bin/lcontainer" "$(HOME)/.lube/bin/lcontainer"; \
	fi
	@if [ -d "/opt/homebrew/bin" ] && [ -w "/opt/homebrew/bin" ]; then \
		ln -sf "$(APP_BUNDLE)/Contents/Resources/app/bin/lcontainer" "/opt/homebrew/bin/lcontainer"; \
	fi
	@echo "Installed CLI -> $(HOME)/.local/bin/lcontainer"
	@echo "Installed App -> $(APP_BUNDLE)"

dist: app
	mkdir -p dist
	rm -rf /tmp/lc_dmg_stage /tmp/lc_tar_stage
	mkdir -p /tmp/lc_dmg_stage "/tmp/lc_tar_stage/lcontainer-$(VERSION)-macos-$(ARCH)/plugins" "/tmp/lc_tar_stage/lcontainer-$(VERSION)-macos-$(ARCH)/resources"
	cp -R "$(APP_BUNDLE)" /tmp/lc_dmg_stage/
	ln -s /Applications /tmp/lc_dmg_stage/Applications
	hdiutil create -volname "Lube Container" -srcfolder /tmp/lc_dmg_stage -ov -format UDZO "dist/LubeContainer-$(VERSION)-macos-$(ARCH).dmg" >/dev/null
	cp -f lcontainer "/tmp/lc_tar_stage/lcontainer-$(VERSION)-macos-$(ARCH)/"
	@for name in $(REQ_PLUGINS); do \
		cp -f "plugins/$${name}$(PLUGIN_EXT)" "/tmp/lc_tar_stage/lcontainer-$(VERSION)-macos-$(ARCH)/plugins/"; \
	done
	cp -R ui resources README.md LICENSE "/tmp/lc_tar_stage/lcontainer-$(VERSION)-macos-$(ARCH)/"
	tar -C /tmp/lc_tar_stage -czf "dist/lcontainer-$(VERSION)-macos-$(ARCH).tar.gz" "lcontainer-$(VERSION)-macos-$(ARCH)"
	cd dist && shasum -a 256 "LubeContainer-$(VERSION)-macos-$(ARCH).dmg" "lcontainer-$(VERSION)-macos-$(ARCH).tar.gz" > SHA256SUMS.txt
	rm -rf /tmp/lc_dmg_stage /tmp/lc_tar_stage

uninstall:
	rm -f "/opt/homebrew/bin/lcontainer" "$(HOME)/.local/bin/lcontainer" "$(HOME)/.lube/bin/lcontainer"
	rm -rf "$(APP_BUNDLE)"

hot: plugin sync-plugins
	LUBE_PLUGINS="plugins" $(LUBE) --hot src/main.lube --dev

test: build
	rm -rf .build_test_plugins && mkdir -p .build_test_plugins
	cp -f plugins/*$(PLUGIN_EXT) .build_test_plugins/
	LUBE_PLUGINS=".build_test_plugins" LUBE_SRC="$(LUBE_DIR)/src" $(LUBE) --build --small tests/run_e2e_tests.lube -o e2e_runner$(EXE)
	cp -f .build_test_plugins/lcontainer_os$(PLUGIN_EXT) plugins/
	rm -rf .build_test_plugins
ifeq ($(UNAME),Darwin)
	codesign --force --sign - --entitlements "$(ENTITLEMENTS)" e2e_runner
endif
	LUBE_PLUGINS="plugins" ./e2e_runner$(EXE)
	rm -f e2e_runner$(EXE)

timelapse:
	@if ls timelapse/frame_*.png >/dev/null 2>&1; then \
		ffmpeg -y -framerate 1.4 -pattern_type glob -i 'timelapse/frame_*.png' -vf "scale=1920:1080,fps=30,format=yuv420p" -c:v libx264 -preset slow -crf 18 timelapse/lcontainer_timelapse.mp4; \
		ffmpeg -y -framerate 1.4 -pattern_type glob -i 'timelapse/frame_*.png' -vf "fps=7,scale=960:540:flags=lanczos,split[s0][s1];[s0]palettegen=max_colors=256[p];[s1][p]paletteuse=dither=bayer:bayer_scale=5" timelapse/lcontainer_timelapse.gif; \
	fi

clean:
	rm -rf build_obj plugins/*$(PLUGIN_EXT) lcontainer lcontainer.exe e2e_runner e2e_runner.exe tests/plugins dist .build_plugins .build_test_plugins
