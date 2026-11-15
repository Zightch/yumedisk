# YumeDisk server packaging.
#
# Usage:
#   make                         build the staging tree only
#   make PACKAGE=1               build and package for the current platform
#   make package                 same as PACKAGE=1
#   make PLATFORM=linux ARCH=amd64
#   make PLATFORM=linux ARCH=arm_hf
#   make build                   build the staging tree only
#   make clean                   remove the current target outputs
#   make distclean               remove every supported target output
#
# Supported PLATFORM/ARCH pairs:
#   windows/amd64
#   linux/amd64
#   linux/arm64
#   linux/arm_hf   (GOARCH=arm GOARM=7)
#   linux/arm      (GOARCH=arm GOARM=5)

SHELL := /bin/sh

GO ?= go
OUT ?= out
PACKAGE ?= 0

HOST_OS := $(shell $(GO) env GOHOSTOS)
HOST_ARCH := $(shell $(GO) env GOHOSTARCH)
HOST_EXE := $(if $(filter windows,$(HOST_OS)),.exe,)

DETECTED_ARCH := $(shell $(GO) env GOARCH)
ifeq ($(DETECTED_ARCH),arm)
DETECTED_GOARM := $(shell $(GO) env GOARM)
ifeq ($(DETECTED_GOARM),7)
DEFAULT_ARCH := arm_hf
else
DEFAULT_ARCH := arm
endif
else
DEFAULT_ARCH := $(DETECTED_ARCH)
endif

PLATFORM ?= $(shell $(GO) env GOOS)
ARCH ?= $(DEFAULT_ARCH)

SUPPORTED := windows/amd64 linux/amd64 linux/arm64 linux/arm_hf linux/arm
TARGET := $(PLATFORM)/$(ARCH)
ifeq ($(filter $(TARGET),$(SUPPORTED)),)
$(error unsupported platform/arch $(TARGET); supported: $(SUPPORTED))
endif

TARGET_GOARCH := $(if $(filter arm_hf,$(ARCH)),arm,$(if $(filter arm,$(ARCH)),arm,$(ARCH)))
TARGET_GOARM := $(if $(filter arm_hf,$(ARCH)),7,$(if $(filter arm,$(ARCH)),5,))

BIN_EXT := $(if $(filter windows,$(PLATFORM)),.exe,)
STAGE := $(OUT)/$(PLATFORM)-$(ARCH)
GATEWAY_BIN := $(STAGE)/gateway/gateway$(BIN_EXT)
STORER_BIN := $(STAGE)/storer/storer$(BIN_EXT)
ARCHIVE_NAME := yumedisk-server-$(PLATFORM)-$(ARCH)
ARCHIVE := $(OUT)/$(ARCHIVE_NAME).$(if $(filter windows,$(PLATFORM)),zip,tar.gz)
FORMAT := $(if $(filter windows,$(PLATFORM)),zip,tar.gz)
PACKAGER := $(OUT)/package$(HOST_EXE)

.PHONY: all package build help clean distclean $(GATEWAY_BIN) $(STORER_BIN)

all: build
ifeq ($(PACKAGE),1)
all: package
endif

package: $(ARCHIVE)

build: $(GATEWAY_BIN) $(STORER_BIN)

help:
	@printf '%s\n' \
	  'make                         build the staging tree for the current platform/arch' \
	  'make PACKAGE=1               build and package for the current platform/arch' \
	  'make package                 same as PACKAGE=1' \
	  'make PLATFORM=linux ARCH=amd64' \
	  'make PLATFORM=linux ARCH=arm64' \
	  'make PLATFORM=linux ARCH=arm_hf' \
	  'make PLATFORM=linux ARCH=arm' \
	  'make PLATFORM=windows ARCH=amd64' \
	  'make build                   build staging tree only' \
	  'make clean                   remove current target outputs' \
	  'make distclean               remove all supported target outputs'

$(PACKAGER): tools/package/main.go
	@mkdir -p "$(OUT)"
	+@GOOS=$(HOST_OS) GOARCH=$(HOST_ARCH) GOARM= $(GO) build -trimpath -o "$@" ./tools/package

$(GATEWAY_BIN): export GOOS = $(PLATFORM)
$(GATEWAY_BIN): export GOARCH = $(TARGET_GOARCH)
$(GATEWAY_BIN): export GOARM = $(TARGET_GOARM)
$(GATEWAY_BIN): export CGO_ENABLED = 0
$(GATEWAY_BIN): cmd/gateway
	@mkdir -p "$(dir $@)"
	+@$(GO) build -trimpath -o "$@" ./cmd/gateway

$(STORER_BIN): export GOOS = $(PLATFORM)
$(STORER_BIN): export GOARCH = $(TARGET_GOARCH)
$(STORER_BIN): export GOARM = $(TARGET_GOARM)
$(STORER_BIN): export CGO_ENABLED = 0
$(STORER_BIN): cmd/storer
	@mkdir -p "$(dir $@)"
	+@$(GO) build -trimpath -o "$@" ./cmd/storer

$(ARCHIVE): $(GATEWAY_BIN) $(STORER_BIN) $(PACKAGER)
	@mkdir -p "$(OUT)"
	"$(PACKAGER)" -format "$(FORMAT)" -src "$(STAGE)" -out "$(ARCHIVE)"
	@printf 'built %s\n' "$(ARCHIVE)"

clean:
	rm -rf "$(STAGE)" "$(ARCHIVE)"

distclean:
	@for target in $(SUPPORTED); do \
	  rm -rf "$(OUT)/$$target"; \
	done
	rm -f "$(OUT)"/yumedisk-server-*.zip "$(OUT)"/yumedisk-server-*.tar.gz "$(PACKAGER)"
