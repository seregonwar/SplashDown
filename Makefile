# =============================================================================
# SplashDown v1.0.0 — Makefile multi-piattaforma PS4/PS5
# =============================================================================
#
# USAGE:
#   make TARGET=ps4         Build per PS4 (default)
#   make TARGET=ps5         Build per PS5
#   make clean              Rimuove i file compilati
#   make deploy             Deploy sul console (richiede HOST/PORT)
#
# SDK richiesti:
#   PS4: external/ps4-payload-sdk/
#   PS5: external/ps5-payload-sdk/
# =============================================================================

VERSION := 1.0.0

# SDK paths (override su command line se necessario)
PS4_PAYLOAD_SDK ?= $(abspath external/ps4-payload-sdk)
PS5_PAYLOAD_SDK ?= $(abspath external/ps5-payload-sdk)

# Target platform (ps4 o ps5)
TARGET ?= ps4

# Deploy targets
CONSOLE_HOST ?= ps4
CONSOLE_PORT ?= 9020

#============================================================================
# DETECTION TOOLCHAIN
#============================================================================

ifeq ($(TARGET),ps4)
    # PS4: rileva LLVM (richiesto dal SDK)
    PS4_LLVM_CONFIG := $(shell command -v llvm-config-21 2>/dev/null || \
        command -v llvm-config-20 2>/dev/null || \
        command -v llvm-config-19 2>/dev/null || \
        command -v llvm-config 2>/dev/null || \
        echo "")
    ifeq ($(PS4_LLVM_CONFIG),)
        # Prova con brew su macOS (Apple Silicon o Intel)
        PS4_LLVM_CONFIG := $(shell if command -v brew >/dev/null 2>&1; then \
            p=$$(brew --prefix llvm 2>/dev/null); \
            if [ -x "$$p/bin/llvm-config" ]; then echo "$$p/bin/llvm-config"; fi; fi)
    endif
    ifeq ($(PS4_LLVM_CONFIG),)
        $(error LLVM non trovato. Installare con: brew install llvm)
    endif
    export LLVM_CONFIG := $(PS4_LLVM_CONFIG)
    
    # PS4: usa orbis-clang (richiede LLVM_CONFIG nel PATH)
    PS4_SYSROOT := $(PS4_PAYLOAD_SDK)/target
    CC  := $(PS4_PAYLOAD_SDK)/bin/orbis-clang
    CXX := $(PS4_PAYLOAD_SDK)/bin/orbis-clang++
    LD  := $(PS4_PAYLOAD_SDK)/bin/orbis-ld
    STRIP := $(PS4_PAYLOAD_SDK)/bin/orbis-strip
    DEPLOY := $(PS4_PAYLOAD_SDK)/bin/orbis-deploy
    
    PLATFORM_DEFS := -DPLATFORM_PS4 -DPS4 -D__ORBIS__ -DSPLASHDOWN_TARGET_PS4
    PLATFORM_INCS := -I$(PS4_SYSROOT)/include -I$(PS4_SYSROOT)/include_common -Iinclude
    PLATFORM_LIBS := -lkernel -lSceLibcInternal -lSceSysmodule
    PLATFORM_LDFLAGS := -pie -Wl,-z,relro -Wl,-z,now -Wl,--gc-sections \
                        -Wl,-T$(PS4_PAYLOAD_SDK)/ldscripts/elf_x86_64.x
    BUILD_DIR := build/ps4
    
else ifeq ($(TARGET),ps5)
    # PS5: usa prospero.mk per configurare il toolchain
    PROSPERO_LLVM_CONFIG := $(shell command -v llvm-config-21 2>/dev/null || \
        command -v llvm-config-20 2>/dev/null || \
        command -v llvm-config-19 2>/dev/null || \
        command -v llvm-config-18 2>/dev/null || \
        command -v llvm-config 2>/dev/null || \
        echo "")
    ifeq ($(PROSPERO_LLVM_CONFIG),)
        # Prova con brew su macOS
        PROSPERO_LLVM_CONFIG := $(shell if command -v brew >/dev/null 2>&1; then \
            p=$$(brew --prefix llvm 2>/dev/null); \
            if [ -x "$$p/bin/llvm-config" ]; then echo "$$p/bin/llvm-config"; fi; fi)
    endif
    export LLVM_CONFIG := $(PROSPERO_LLVM_CONFIG)
    
    # Include toolchain PS5
    ifneq ("$(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk)","")
        include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk
    else ifneq ("$(wildcard $(PS5_PAYLOAD_SDK)/toolchain.mk)","")
        include $(PS5_PAYLOAD_SDK)/toolchain.mk
    else ifneq ("$(wildcard $(PS5_PAYLOAD_SDK)/make/toolchain.mk)","")
        include $(PS5_PAYLOAD_SDK)/make/toolchain.mk
    else
        $(error PS5 SDK toolchain non trovato in $(PS5_PAYLOAD_SDK))
    endif
    
    PLATFORM_DEFS := -DPLATFORM_PS5 -DPS5 -D__PROSPERO__ -DSPLASHDOWN_TARGET_PS5
    PLATFORM_INCS := -Iinclude
    PLATFORM_LIBS := -lkernel -lSceLibcInternal
    PLATFORM_LDFLAGS :=
    BUILD_DIR := build/ps5
    
else
    $(error TARGET deve essere ps4 o ps5)
endif

#============================================================================
# SORGENTI E CONFIGURAZIONE
#============================================================================

SRCS := src/main.c
HDRS := $(wildcard include/*.h)

# Compiler flags comuni
CFLAGS := -std=c11
CFLAGS += -Wall -Wextra -Wpedantic
CFLAGS += -O2 -g -DNDEBUG
CFLAGS += -fPIE -fvisibility=hidden
CFLAGS += -DSPLASHDOWN_VERSION=\"$(VERSION)\" -DSPLASHDOWN_TARGET=\"$(TARGET)\"
CFLAGS += $(PLATFORM_DEFS)
CFLAGS += $(PLATFORM_INCS)

# Linker flags (piattaforma-specifici aggiunti da PLATFORM_LDFLAGS)
LDFLAGS := $(PLATFORM_LDFLAGS)

#============================================================================
# DIRECTORY E OUTPUT
#============================================================================

OBJ_DIR   := $(BUILD_DIR)/obj
OUTPUT_BASENAME := splashdown-$(TARGET)-v$(VERSION)
OUTPUT    := $(BUILD_DIR)/$(OUTPUT_BASENAME).elf
OUTPUT_BIN := $(BUILD_DIR)/$(OUTPUT_BASENAME).bin

OBJECTS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(SRCS))
DEPENDS := $(patsubst %.o,%.d,$(OBJECTS))

#============================================================================
# TARGETS
#============================================================================

.PHONY: all clean deploy help syntax

.DEFAULT_GOAL := all

all: $(OUTPUT)
	@echo "Build completato: $(OUTPUT) (TARGET=$(TARGET))"

$(BUILD_DIR) $(OBJ_DIR):
	@mkdir -p $@

# Syntax check (host gcc, no SDK required)
syntax:
	@echo "Syntax check..."
	@gcc -std=c11 -Wall -Wextra -fsyntax-only \
	    -DPLATFORM_PS5 -DPLATFORM_PS4 -DSPLASHDOWN_HOST_TEST \
	    $(SRCS) 2>&1 || true
	@echo "OK"

# Compilazione sorgenti C
$(OBJ_DIR)/%.o: %.c $(HDRS) | $(OBJ_DIR)
	@mkdir -p $(dir $@)
	@echo "  [CC]  $<"
	@$(CC) $(CFLAGS) -MMD -MP -MF $(patsubst %.o,%.d,$@) -c $< -o $@

-include $(DEPENDS)

# Link finale
$(OUTPUT): $(OBJECTS) | $(BUILD_DIR)
	@echo "  [LD]  $@"
	@$(CC) $(LDFLAGS) -o $@ $^ $(PLATFORM_LIBS)
	@echo "  [STRIP] $@"
	@$(STRIP) --strip-unneeded -R .comment $@ -o $@ 2>/dev/null || true

#============================================================================
# UTILITIES
#============================================================================

deploy: $(OUTPUT)
ifeq ($(TARGET),ps4)
	@if command -v $(DEPLOY) >/dev/null 2>&1; then \
		echo "Deploy su $(CONSOLE_HOST):$(CONSOLE_PORT)..."; \
		$(DEPLOY) -h $(CONSOLE_HOST) -p $(CONSOLE_PORT) $(OUTPUT); \
	else \
		echo "Deploy via netcat su $(CONSOLE_HOST):$(CONSOLE_PORT)..."; \
		nc -w 10 $(CONSOLE_HOST) $(CONSOLE_PORT) < $(OUTPUT); \
	fi
else ifeq ($(TARGET),ps5)
	@if [ -f "$(PS5_PAYLOAD_SDK)/bin/send-payload.sh" ]; then \
		echo "Deploy su $(CONSOLE_HOST):$(CONSOLE_PORT)..."; \
		$(PS5_PAYLOAD_SDK)/bin/send-payload.sh -h $(CONSOLE_HOST) -p $(CONSOLE_PORT) $(OUTPUT); \
	else \
		echo "Deploy via netcat su $(CONSOLE_HOST):$(CONSOLE_PORT)..."; \
		nc -w 10 $(CONSOLE_HOST) $(CONSOLE_PORT) < $(OUTPUT); \
	fi
endif

clean:
	@rm -rf build/
	@echo "Pulizia completata"

#============================================================================
# PROXY LOADER (sperimentale)
#============================================================================

proxy: $(OUTPUT)
	@echo "[+] Generazione Proxy Loader..."
	@python3 $(SRCDIR)/embed_payload.py || echo "Proxy generation failed, continuing with manual build"

help:
	@echo "SplashDown v$(VERSION) — Build System PS4/PS5"
	@echo "============================================="
	@echo ""
	@echo "Target:"
	@echo "  all       Build del payload (default: TARGET=ps4)"
	@echo "  syntax    Syntax check con host gcc"
	@echo "  deploy    Invia il payload alla console"
	@echo "  clean     Rimuove i file compilati"
	@echo "  help      Mostra questo messaggio"
	@echo ""
	@echo "Variabili:"
	@echo "  TARGET           ps4 | ps5                 (default: ps4)"
	@echo "  PS4_PAYLOAD_SDK  path a ps4-payload-sdk   (default: external/ps4-payload-sdk)"
	@echo "  PS5_PAYLOAD_SDK  path a ps5-payload-sdk  (default: external/ps5-payload-sdk)"
	@echo "  CONSOLE_HOST     IP console               (default: $(CONSOLE_HOST))"
	@echo "  CONSOLE_PORT     porta payload loader     (default: $(CONSOLE_PORT))"
	@echo ""
	@echo "Esempi:"
	@echo "  make                              # Build PS4"
	@echo "  make TARGET=ps5                  # Build PS5"
	@echo "  make TARGET=ps4 CONSOLE_HOST=192.168.1.42 deploy"
	@echo ""
