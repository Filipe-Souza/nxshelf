# NX Shelf - builds nxshelf.nro with devkitA64 + libnx.
# Needs the devkitPro packages: switch-dev switch-curl switch-zstd switch-zlib
# switch-freetype switch-libjpeg-turbo
# (or just run ./build.sh, which uses the devkitpro/devkita64 container).

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=<path to>/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

TARGET      := nxshelf
# Object files and other scratch go to BUILD; what the build is for
# (nxshelf.nro, with its .elf and .nacp) goes to RESULTS, which is also where
# forwarder/build.sh puts its NSP.
BUILD       := build
RESULTS     := build_results
SOURCES     := source source/platform/nx
APP_TITLE   := NX Shelf
APP_AUTHOR  := nxshelf
# Development builds carry this placeholder. A release takes its version from
# its git tag: the workflow in .github/workflows passes APP_VERSION=<tag>.
APP_VERSION := 0.0.0-dev

ARCH     := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS   := -g -Wall -Wextra -O2 -ffunction-sections $(ARCH) -D__SWITCH__ \
            -DAPP_VERSION=\"$(APP_VERSION)\" $(INCLUDE)
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := -lcurl -lzstd -lfreetype -lharfbuzz -lfreetype -lbz2 -lpng16 -ljpeg -lz -lnx -lm
LIBDIRS  := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))
#---------------------------------------------------------------------------------
export OUTPUT  := $(CURDIR)/$(RESULTS)/$(TARGET)
export TOPDIR  := $(CURDIR)
export VPATH   := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR := $(CURDIR)/$(BUILD)

CFILES := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export LD      := $(CC)
export OFILES  := $(CFILES:.c=.o)
export INCLUDE := $(foreach dir,$(SOURCES),-I$(CURDIR)/$(dir)) \
                  $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(PORTLIBS)/include/freetype2 \
                  -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export APP_ICON := $(if $(wildcard $(CURDIR)/icon.jpg),$(CURDIR)/icon.jpg,$(LIBNX)/default_icon.jpg)
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(OUTPUT).nacp

.PHONY: all clean $(BUILD)

all: $(BUILD)

$(BUILD):
	@mkdir -p $@ $(RESULTS)
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@rm -fr $(BUILD) $(OUTPUT).nro $(OUTPUT).nacp $(OUTPUT).elf

#---------------------------------------------------------------------------------
else

DEPENDS := $(OFILES:.o=.d)

all: $(OUTPUT).nro

$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES)

-include $(DEPENDS)

endif
