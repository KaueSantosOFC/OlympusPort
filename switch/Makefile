#---------------------------------------------------------------------------------
.SUFFIXES:
#---------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment. export DEVKITPRO=/opt/devkitpro")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

#---------------------------------------------------------------------------------
ifeq ($(STRICT),1)
# Strict build for emulator runs: null-page accesses are reported (see X64_ADDR in x64ctx.h)
TARGET		:=	gow3_switch_strict
BUILD		:=	build_strict
else ifeq ($(PGO),gen)
# Profile-guided optimisation, step 1 (log 208): the game's recompiled code counts its branches and
# calls; live_cmd "pgo" writes the counts to sdmc:/switch/gow3/pgo (tools/pgo.py fetches them)
TARGET		:=	gow3_switch_pgogen
BUILD		:=	build_pgogen
else ifeq ($(PGO),use)
# step 2: the same code compiled with those counts (out/pgo)
TARGET		:=	gow3_switch
BUILD		:=	build_pgouse
else
TARGET		:=	gow3_switch
BUILD		:=	build
endif
SOURCES		:=	source source/game source/pcrt source/precomp ../third_party/LibAtrac9/C/src
DATA		:=	data
INCLUDES	:=	include ..

APP_TITLE	:=	God of War III Remastered (Switch Lite)
APP_AUTHOR	:=	devkakau
APP_VERSION	:=	0.1.10-alpha
APP_TITLEID	:=	0100623001020000

#---------------------------------------------------------------------------------
# Options for code generation
#---------------------------------------------------------------------------------
ARCH		:=	-march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE

CFLAGS		:=	-g -Wall -O2 -ffunction-sections \
				$(ARCH) $(DEFINES)

CFLAGS		+=	$(INCLUDE) -D__SWITCH__ -I$(PORTLIBS)/include/freetype2
# the launcher's header (main.c)
CFLAGS		+=	-DGOW3_VERSION=\"$(APP_VERSION)\"
# x86 rounds every SSE multiply and add: no fused multiply-add in the recompiled code (with the
# registers promoted to locals GCC fused ~11800 of them, and the menu camera came out wrong, log 144)
CFLAGS		+=	-ffp-contract=off
# x86 has no type-based aliasing: the translated code stores a dword and reloads the qword at
# the same stack slot through pointers of other types. With the registers in locals GCC moved
# such a load above the store (f_0xf840 read a stale 0, menu and camera broken in
# log 144; found by tools/promote_diff)
CFLAGS		+=	-fno-strict-aliasing
ifeq ($(STRICT),1)
CFLAGS	+=	-DX64_STRICT_MEM
endif
# A270 diagnostic build: the guest accesses inside a watched range reported by x86 RVA (live_cmd "vigia ...", camera_diag.c)
ifeq ($(WATCH),1)
CFLAGS	+=	-DX64_STRICT_MEM -DX64_MEM_WATCH
endif

CXXFLAGS	:=	$(CFLAGS) -fno-rtti -fno-exceptions

# PGO: only the game's code (source/game) and the dispatcher (x64ctx.c) are instrumented
ifeq ($(PGO),gen)
# no value profiling: its indirect-call profiler keeps state in TLS, which guest coroutines do not
# have where it runs (log 208: __gcov_indirect_call_profiler_v4 faulted at 0x690 at start)
PGO_FLAGS	:=	-fprofile-generate=/switch/gow3/pgo -fprofile-update=single -fno-profile-values -DGOW3_PGO_GEN
endif
ifeq ($(PGO),use)
# -fprofile-correction: the counts come from several threads updating them without atomics (and a
# reset while they run), so some flows do not add up (log 208: "corrupted profile info" in x64ctx.c)
PGO_FLAGS	:=	-fprofile-use=$(TOPDIR)/../out/pgo -fprofile-partial-training -fprofile-correction -fno-profile-values -Wno-missing-profile -Wno-coverage-mismatch
endif

ASFLAGS		:=	-g $(ARCH)
LDFLAGS		=	-specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map) -Wl,--wrap=__cxa_throw -Wl,--wrap=__libnx_exception_entry \
			-Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=aligned_alloc,--wrap=posix_memalign \
			-Wl,--wrap=_free_r,--wrap=_realloc_r
ifeq ($(PGO),gen)
LDFLAGS		+=	-fprofile-generate
endif

# deko3d: the release library (A196: the debug one's checks and context per call were ~1% of the GPU thread);
# DKDEBUG=1 links the debug one, which reports errors through cbDebug (what made the first deko3d logs readable)
ifeq ($(DKDEBUG),1)
DEKO3D_LIB	:=	-ldeko3dd
else
DEKO3D_LIB	:=	-ldeko3d
endif
# UAM (deko3d shader compiler) as one object exporting only gow3_uam_* (tools/uam_build/build_switch.py)
LIBS		:=	$(TOPDIR)/gpulib/build/libgow3shader.a $(TOPDIR)/../out/uam_switch/gow3_uam.o $(DEKO3D_LIB) -lglad -lEGL -lglapi -ldrm_nouveau -lavcodec -lswscale -lswresample -lavutil -ldav1d -lfreetype -lharfbuzz -lfreetype -lpng -lbz2 -llz4 -lz -lnx -lstdc++ -lm

#---------------------------------------------------------------------------------
LIBDIRS		:=	$(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))

export OUTPUT	:=	$(CURDIR)/$(TARGET)
export TOPDIR	:=	$(CURDIR)

export VPATH	:=	$(foreach dir,$(SOURCES),$(CURDIR)/$(dir)) \
					$(foreach dir,$(DATA),$(CURDIR)/$(dir))

export DEPSDIR	:=	$(CURDIR)/$(BUILD)

CFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
CPPFILES	:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.cpp)))
SFILES		:=	$(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.s)))
BINFILES	:=	$(foreach dir,$(DATA),$(notdir $(wildcard $(dir)/*.*)))

ifeq ($(strip $(CPPFILES)),)
	export LD	:=	$(CC)
else
	export LD	:=	$(CXX)
endif

export OFILES_BIN	:=	$(addsuffix .o,$(BINFILES))
export OFILES_SRC	:=	$(CPPFILES:.cpp=.o) $(CFILES:.c=.o) $(SFILES:.s=.o)
export OFILES 		:=	$(OFILES_BIN) $(OFILES_SRC)
export HFILES_BIN	:=	$(addsuffix .h,$(subst .,_,$(BINFILES)))

export INCLUDE		:=	$(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) \
						$(foreach dir,$(LIBDIRS),-I$(dir)/include) \
						-I$(CURDIR)/$(BUILD)

export LIBPATHS	:=	$(foreach dir,$(LIBDIRS),-L$(dir)/lib)

# The NRO's asset section, its icon and NACP: Sphaira's "Install Forwarder" (the four-core mode, A181) reads them
# ("falha ao analisar NRO" without); the homebrew menu never needed them
ifneq ($(wildcard $(CURDIR)/icon.jpg),)
export APP_ICON	:=	$(CURDIR)/icon.jpg
else
export APP_ICON	:=	$(LIBNX)/default_icon.jpg
endif
export NROFLAGS	+=	--icon=$(APP_ICON) --nacp=$(OUTPUT).nacp

.PHONY: $(BUILD) clean all

all: $(BUILD)

$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile

clean:
	@echo clean ...
	@rm -fr $(BUILD) $(TARGET).pfs0 $(TARGET).nso $(TARGET).nro $(TARGET).nacp $(TARGET).elf

else

$(OUTPUT).nro	:	$(OUTPUT).elf $(OUTPUT).nacp

$(OUTPUT).elf	:	$(OFILES) $(TOPDIR)/gpulib/build/libgow3shader.a

$(OFILES_SRC)	:	$(HFILES_BIN)

ifneq ($(PGO_FLAGS),)
PGO_OBJS	:=	$(patsubst %.c,%.o,$(notdir $(wildcard $(TOPDIR)/source/game/*.c))) x64ctx.o
$(PGO_OBJS)	:	CFLAGS += $(PGO_FLAGS)
endif

%.bin.o %_bin.h :	%.bin
	@echo $(notdir $<)
	@$(bin2o)

-include $(DEPSDIR)/*.d

endif
