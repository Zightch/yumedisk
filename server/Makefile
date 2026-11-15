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

GO ?= go
OUT ?= out
PACKAGE ?= 0

HOST_OS := $(shell $(GO) env GOHOSTOS)
HOST_ARCH := $(shell $(GO) env GOHOSTARCH)
HOST_EXE := $(if $(filter windows,$(HOST_OS)),.exe,)

ifeq ($(HOST_OS),windows)
SHELL := cmd.exe
else
SHELL := /bin/sh
endif

ifeq ($(HOST_OS),windows)
MKDIR_CMD = if not exist "$(subst /,\,$(1))" mkdir "$(subst /,\,$(1))"
RM_RF_CMD = if exist "$(subst /,\,$(1))" rmdir /s /q "$(subst /,\,$(1))"
RM_F_CMD = if exist "$(subst /,\,$(1))" del /q "$(subst /,\,$(1))"
RM_GLOB_CMD = if exist "$(subst /,\,$(1))" del /q "$(subst /,\,$(1))"
else
MKDIR_CMD = mkdir -p '$(1)'
RM_RF_CMD = rm -rf '$(1)'
RM_F_CMD = rm -f '$(1)'
RM_GLOB_CMD = rm -f $(1)
endif

DIR_OF = $(patsubst %/,%,$(dir $(1)))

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
	@echo make                         build the staging tree for the current platform/arch
	@echo make PACKAGE=1               build and package for the current platform/arch
	@echo make package                 same as PACKAGE=1
	@echo make PLATFORM=linux ARCH=amd64
	@echo make PLATFORM=linux ARCH=arm64
	@echo make PLATFORM=linux ARCH=arm_hf
	@echo make PLATFORM=linux ARCH=arm
	@echo make PLATFORM=windows ARCH=amd64
	@echo make build                   build staging tree only
	@echo make clean                   remove current target outputs
	@echo make distclean               remove all supported target outputs

$(PACKAGER): export GOOS = $(HOST_OS)
$(PACKAGER): export GOARCH = $(HOST_ARCH)
$(PACKAGER): export GOARM =
$(PACKAGER): tools/package/main.go
	@$(call MKDIR_CMD,$(OUT))
	+@$(GO) build -trimpath -o "$@" ./tools/package

$(GATEWAY_BIN): export GOOS = $(PLATFORM)
$(GATEWAY_BIN): export GOARCH = $(TARGET_GOARCH)
$(GATEWAY_BIN): export GOARM = $(TARGET_GOARM)
$(GATEWAY_BIN): export CGO_ENABLED = 0
$(GATEWAY_BIN): cmd/gateway
	@$(call MKDIR_CMD,$(call DIR_OF,$@))
	+@$(GO) build -trimpath -o "$@" ./cmd/gateway

$(STORER_BIN): export GOOS = $(PLATFORM)
$(STORER_BIN): export GOARCH = $(TARGET_GOARCH)
$(STORER_BIN): export GOARM = $(TARGET_GOARM)
$(STORER_BIN): export CGO_ENABLED = 0
$(STORER_BIN): cmd/storer
	@$(call MKDIR_CMD,$(call DIR_OF,$@))
	+@$(GO) build -trimpath -o "$@" ./cmd/storer

$(ARCHIVE): $(GATEWAY_BIN) $(STORER_BIN) $(PACKAGER)
	@$(call MKDIR_CMD,$(OUT))
	"$(PACKAGER)" -format "$(FORMAT)" -src "$(STAGE)" -out "$(ARCHIVE)"
	@echo built $(ARCHIVE)

clean:
	@$(call RM_RF_CMD,$(STAGE))
	@$(call RM_F_CMD,$(ARCHIVE))

distclean:
	@$(call RM_RF_CMD,$(OUT)/windows-amd64)
	@$(call RM_RF_CMD,$(OUT)/linux-amd64)
	@$(call RM_RF_CMD,$(OUT)/linux-arm64)
	@$(call RM_RF_CMD,$(OUT)/linux-arm_hf)
	@$(call RM_RF_CMD,$(OUT)/linux-arm)
	@$(call RM_GLOB_CMD,$(OUT)/yumedisk-server-*.zip)
	@$(call RM_GLOB_CMD,$(OUT)/yumedisk-server-*.tar.gz)
	@$(call RM_F_CMD,$(OUT)/package)
	@$(call RM_F_CMD,$(OUT)/package.exe)
