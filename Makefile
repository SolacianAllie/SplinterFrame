# SPDX-License-Identifier: GPL-3.0-or-later

CC ?= gcc
CXX ?= g++
PKG_CONFIG ?= pkg-config

CXXFLAGS ?= -O2 -std=c++17
CFLAGS ?= -O2

# Point these at the OpenVR headers and library used for building.
OPENVR_INC ?=
OPENVR_LIBDIR ?=

CPPFLAGS += $(if $(OPENVR_INC),-I$(OPENVR_INC))
LDFLAGS += $(if $(OPENVR_LIBDIR),-L$(OPENVR_LIBDIR))
OPENVR_LIBS ?= -lopenvr_api

FREETYPE_ZLIB_CFLAGS := $(shell $(PKG_CONFIG) --cflags freetype2 zlib)
FREETYPE_ZLIB_LIBS := $(shell $(PKG_CONFIG) --libs freetype2 zlib)
RPATH_ORIGIN = -Wl,-rpath,'$$ORIGIN'

BUILD_DIR := build
PREFIX ?= $(HOME)/.local
BINDIR := $(PREFIX)/bin
APPSHARE := $(PREFIX)/share/frame-nightvision-app
APPLIB := $(PREFIX)/lib/frame-nightvision-app
SIDECAMLIB := $(PREFIX)/lib/frame-sidecam

.PHONY: all clean install

all: $(BUILD_DIR)/frame-nightvision-panel $(BUILD_DIR)/frame-nightvision-camera-source \
	$(BUILD_DIR)/sidecam_viewer $(BUILD_DIR)/libsidecam-hook.so

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/frame-nightvision-panel: src/frame_nightvision_panel.cpp src/sidecam_shm.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(FREETYPE_ZLIB_CFLAGS) $< -o $@ \
		$(FREETYPE_ZLIB_LIBS) -lvulkan -lpthread $(LDFLAGS) $(OPENVR_LIBS) $(RPATH_ORIGIN)

$(BUILD_DIR)/frame-nightvision-camera-source: src/frame-nightvision-camera-source.cpp | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $< -o $@ $(LDFLAGS) $(OPENVR_LIBS) $(RPATH_ORIGIN)

$(BUILD_DIR)/sidecam_viewer: src/sidecam_viewer.cpp src/sidecam_shm.h | $(BUILD_DIR)
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $< -o $@ \
		-lvulkan -lpthread $(LDFLAGS) $(OPENVR_LIBS) $(RPATH_ORIGIN)

$(BUILD_DIR)/libsidecam-hook.so: src/sidecam_hook.c src/sidecam_shm.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -fPIC -shared $< -o $@ -ldl -lpthread

install: all
	install -d $(DESTDIR)$(BINDIR) $(DESTDIR)$(APPLIB) $(DESTDIR)$(SIDECAMLIB) \
		$(DESTDIR)$(APPSHARE) $(DESTDIR)$(PREFIX)/share/applications
	install -m 0755 src/frame-nightvision $(DESTDIR)$(BINDIR)/frame-nightvision
	install -m 0755 $(BUILD_DIR)/frame-nightvision-panel $(DESTDIR)$(APPLIB)/frame-nightvision-panel
	install -m 0755 $(BUILD_DIR)/frame-nightvision-camera-source $(DESTDIR)$(APPLIB)/frame-nightvision-camera-source
	install -m 0755 $(BUILD_DIR)/libsidecam-hook.so $(DESTDIR)$(APPLIB)/libsidecam-hook.so
	install -m 0755 $(BUILD_DIR)/libsidecam-hook.so $(DESTDIR)$(APPSHARE)/libsidecam-hook.so
	install -m 0755 $(BUILD_DIR)/sidecam_viewer $(DESTDIR)$(SIDECAMLIB)/sidecam_viewer
	install -m 0644 assets/icon.png assets/header.png assets/capsule.png $(DESTDIR)$(APPSHARE)/
	install -m 0644 assets/icon.png $(DESTDIR)$(APPSHARE)/icon-splinterframe.png
	sed 's#/home/steamos#$(HOME)#g' assets/nightvision.vrmanifest > $(DESTDIR)$(APPSHARE)/nightvision.vrmanifest
	sed 's#/home/steamos#$(HOME)#g' assets/frame-nightvision.desktop > $(DESTDIR)$(PREFIX)/share/applications/frame-nightvision.desktop
	@if [ -n "$(OPENVR_LIBDIR)" ] && [ -f "$(OPENVR_LIBDIR)/libopenvr_api.so" ]; then \
		install -m 0644 "$(OPENVR_LIBDIR)/libopenvr_api.so" "$(DESTDIR)$(APPLIB)/libopenvr_api.so"; \
		install -m 0644 "$(OPENVR_LIBDIR)/libopenvr_api.so" "$(DESTDIR)$(SIDECAMLIB)/libopenvr_api.so"; \
	fi

clean:
	rm -rf $(BUILD_DIR)
