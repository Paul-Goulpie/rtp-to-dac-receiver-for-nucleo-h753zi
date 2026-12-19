# RTP L16 receiver for NUCLEO-H753ZI
#
#   make                 build
#   make flash           program the board and run
#   make debug           flash, then open GDB (OpenOCD started in the background)
#   make help            all targets

TARGET    := rtp-dac
BUILD     := build
CROSS     ?= arm-none-eabi-
OPENOCD   ?= openocd
# First GDB that really starts (some vendor builds lack a shared library)
GDB       ?= $(shell for g in $(CROSS)gdb gdb-multiarch; do $$g --version >/dev/null 2>&1 && echo $$g && break; done)
HOSTCC    ?= gcc
PORT      ?= /dev/ttyACM0
RENODE    ?= renode
OPT       ?= -O2

CC        := $(CROSS)gcc
OBJCOPY   := $(CROSS)objcopy
SIZE      := $(CROSS)size

CUBE      := third_party/STM32CubeH7
CMSIS_DEV := $(CUBE)/Drivers/CMSIS/Device/ST/STM32H7xx
HAL       := $(CUBE)/Drivers/STM32H7xx_HAL_Driver
RTOS      := third_party/FreeRTOS-Kernel
LWIP      := third_party/lwip
CLI       := third_party/embedded-cli/lib
OPUS_DIR  := third_party/opus

# --- Sources ---------------------------------------------------------------

APP_SRC := $(wildcard src/*.c src/*/*.c)
# Web interface: WEB=0 builds without it, and without TCP
WEB ?= 1
ifeq ($(WEB),0)
APP_SRC := $(filter-out src/web/%,$(APP_SRC))
else ifneq ($(WEB),1)
$(error WEB must be 0 or 1)
endif

# PTP slave: PTP=0 builds without it, PTP_START=1 starts it at power-up
PTP ?= 1
PTP_START ?= 0
ifeq ($(PTP),0)
APP_SRC := $(filter-out src/ptp/%,$(APP_SRC))
else ifneq ($(PTP),1)
$(error PTP must be 0 or 1)
endif
ifeq ($(filter 0 1,$(PTP_START)),)
$(error PTP_START must be 0 or 1)
endif

# Opus decoder: OPUS=0 builds without it, CODEC1=opus and CODEC2=opus select it at power-up
OPUS ?= 1
CODEC1 ?= l16
CODEC2 ?= l16
ifeq ($(OPUS),0)
APP_SRC := $(filter-out src/audio/opus_%,$(APP_SRC))
else ifneq ($(OPUS),1)
$(error OPUS must be 0 or 1)
endif
ifneq ($(filter-out l16 opus,$(CODEC1) $(CODEC2)),)
$(error CODEC1 and CODEC2 must be l16 or opus)
endif
ifeq ($(OPUS)$(filter opus,$(CODEC1) $(CODEC2)),0opus)
$(error OPUS=0 cannot play opus)
endif

VENDOR_SRC := \
	$(CMSIS_DEV)/Source/Templates/system_stm32h7xx.c \
	$(RTOS)/tasks.c $(RTOS)/queue.c $(RTOS)/list.c \
	$(RTOS)/portable/GCC/ARM_CM7/r0p1/port.c \
	$(RTOS)/portable/MemMang/heap_4.c \
	$(addprefix $(LWIP)/src/core/, def.c inet_chksum.c init.c ip.c mem.c memp.c \
		netif.c pbuf.c sys.c tcp.c tcp_in.c tcp_out.c timeouts.c udp.c) \
	$(addprefix $(LWIP)/src/core/ipv4/, acd.c autoip.c dhcp.c etharp.c icmp.c igmp.c \
		ip4.c ip4_addr.c) \
	$(LWIP)/src/api/tcpip.c \
	$(LWIP)/src/netif/ethernet.c \
	$(LWIP)/contrib/ports/freertos/sys_arch.c \
	$(CLI)/src/embedded_cli.c

# Fixed point: no slower than floating point here, smaller, and a much lower peak load
-include $(OPUS_DIR)/celt_sources.mk $(OPUS_DIR)/silk_sources.mk $(OPUS_DIR)/opus_sources.mk
OPUS_SRC := $(addprefix $(OPUS_DIR)/, $(CELT_SOURCES) $(SILK_SOURCES) $(SILK_SOURCES_FIXED) $(OPUS_SOURCES))
OPUS_FLAGS := -DOPUS_BUILD -DVAR_ARRAYS -DFIXED_POINT=1 -DDISABLE_FLOAT_API -DENABLE_HARDENING \
	-DHAVE_LRINT -DHAVE_LRINTF -DPACKAGE_VERSION='"1.6.1"' \
	-I$(OPUS_DIR) $(addprefix -I$(OPUS_DIR)/, include celt silk silk/fixed)
OPUS_ARM := -DOPUS_ARM_ASM -DOPUS_ARM_INLINE_ASM -DOPUS_ARM_INLINE_EDSP -DOPUS_ARM_INLINE_MEDIA
ifeq ($(OPUS),1)
VENDOR_SRC += $(OPUS_SRC)
endif

ASM_SRC := $(CMSIS_DEV)/Source/Templates/gcc/startup_stm32h753xx.s

APP_OBJ    := $(APP_SRC:%.c=$(BUILD)/%.o)
VENDOR_OBJ := $(VENDOR_SRC:%.c=$(BUILD)/%.o) $(ASM_SRC:%.s=$(BUILD)/%.o)
OBJ        := $(APP_OBJ) $(VENDOR_OBJ)

# --- Flags -----------------------------------------------------------------

CPU := -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard

DEFS := -DSTM32H753xx -DUSE_PWR_LDO_SUPPLY -DWEB_ENABLED=$(WEB) \
	-DPTP_ENABLED=$(PTP) -DPTP_START=$(PTP_START) -DOPUS_ENABLED=$(OPUS) \
	-DAUDIO_CODEC1=CODEC_$(if $(filter opus,$(CODEC1)),OPUS,L16) \
	-DAUDIO_CODEC2=CODEC_$(if $(filter opus,$(CODEC2)),OPUS,L16)
# PLL source: hsi (internal oscillator) or hse (ST-LINK clock)
CLOCK ?= hsi
ifeq ($(CLOCK),hsi)
DEFS += -DCLOCK_SOURCE_HSI
else ifneq ($(CLOCK),hse)
$(error CLOCK must be hsi or hse)
endif
# CPU clock: 480, or 384 for silicon revision Y. The ST-LINK clock is about 1.7 %
# fast: 480 MHz would really be 488, above the maximum.
CPU_MHZ ?= $(if $(filter hse,$(CLOCK)),384,480)
ifeq ($(filter 480 384,$(CPU_MHZ)),)
$(error CPU_MHZ must be 480 or 384)
endif
ifeq ($(CLOCK)$(CPU_MHZ),hse480)
$(error CLOCK=hse needs CPU_MHZ=384)
endif
DEFS += -DCPU_MHZ=$(CPU_MHZ)
# Optional default streams of channels 1 and 2, e.g. make GROUP=239.69.1.10 GROUP2=239.69.1.11
ifneq ($(GROUP),)
DEFS += -DRTP_DEFAULT_GROUP='"$(GROUP)"'
endif
ifneq ($(GROUP2),)
DEFS += -DRTP_DEFAULT_GROUP2='"$(GROUP2)"'
endif

INC := -Iconfig -Isrc $(addprefix -I, $(wildcard src/*/))
SYSINC := $(addprefix -isystem , \
	$(CUBE)/Drivers/CMSIS/Include $(CMSIS_DEV)/Include $(HAL)/Inc \
	$(RTOS)/include $(RTOS)/portable/GCC/ARM_CM7/r0p1 \
	$(LWIP)/src/include $(LWIP)/contrib/ports/freertos/include \
	$(CLI)/include $(OPUS_DIR)/include)

COMMON  := $(CPU) $(DEFS) $(INC) $(SYSINC) $(OPT) -g3 -std=gnu11 \
	-ffunction-sections -fdata-sections -fno-common -MMD -MP
APP_CFLAGS    := $(COMMON) -Wall -Wextra -Wshadow -Wdouble-promotion -Wundef
VENDOR_CFLAGS := $(COMMON) -w

LDSCRIPT := ld/stm32h753zi.ld
LDFLAGS  := $(CPU) -T$(LDSCRIPT) --specs=nano.specs -Wl,--gc-sections \
	-Wl,-Map=$(BUILD)/$(TARGET).map -Wl,--undefined=uxTopUsedPriority \
	-Wl,--print-memory-usage -Wl,--no-warn-rwx-segments
LDLIBS   := -lm

ELF := $(BUILD)/$(TARGET).elf

# --- Build -----------------------------------------------------------------

.PHONY: all flash erase reset openocd debug attach monitor test size clean submodules help emu

all: $(ELF) $(BUILD)/$(TARGET).bin $(BUILD)/$(TARGET).hex

$(CMSIS_DEV)/Include/stm32h753xx.h $(RTOS)/tasks.c $(LWIP)/src/core/init.c $(OPUS_DIR)/include/opus.h:
	@echo "Missing submodules, run: make submodules"; exit 1

$(ELF): $(OBJ) $(LDSCRIPT)
	@echo "  LD  $@"
	@$(CC) $(LDFLAGS) $(OBJ) $(LDLIBS) -o $@
	@$(SIZE) $@

$(BUILD)/%.bin: $(BUILD)/%.elf
	@$(OBJCOPY) -O binary $< $@

$(BUILD)/%.hex: $(BUILD)/%.elf
	@$(OBJCOPY) -O ihex $< $@

# Rebuild when flags change
$(BUILD)/flags: FORCE
	@mkdir -p $(@D)
	@echo '$(subst ','\'',$(APP_CFLAGS) $(VENDOR_CFLAGS))' | cmp -s - $@ || \
		echo '$(subst ','\'',$(APP_CFLAGS) $(VENDOR_CFLAGS))' > $@
FORCE:

$(APP_OBJ): $(BUILD)/%.o: %.c $(BUILD)/flags | $(CMSIS_DEV)/Include/stm32h753xx.h
	@mkdir -p $(@D)
	@echo "  CC  $<"
	@$(CC) $(APP_CFLAGS) -c $< -o $@

$(BUILD)/third_party/%.o: third_party/%.c $(BUILD)/flags
	@mkdir -p $(@D)
	@echo "  CC  $<"
	@$(CC) $(VENDOR_CFLAGS) -c $< -o $@

$(BUILD)/$(OPUS_DIR)/%.o: VENDOR_CFLAGS += $(OPUS_FLAGS) $(OPUS_ARM)

$(BUILD)/third_party/%.o: third_party/%.s $(BUILD)/flags
	@mkdir -p $(@D)
	@echo "  AS  $<"
	@$(CC) $(CPU) -g3 -c $< -o $@

# GCC leaves them out of the dependencies, as system headers include them
$(OBJ): $(wildcard config/*.h config/*/*.h)

# The page is stored compressed and sent as is
$(BUILD)/index.html.gz: src/web/index.html
	@mkdir -p $(@D)
	gzip -9nc $< > $@

$(BUILD)/src/web/web_page.o: $(BUILD)/index.html.gz
$(BUILD)/src/web/web_page.o: APP_CFLAGS += -DWEB_PAGE_FILE='"$(BUILD)/index.html.gz"'

size: $(ELF)
	$(SIZE) -A -x $(ELF)

clean:
	rm -rf $(BUILD)

# Only the two nested submodules that are really used are fetched
submodules:
	git submodule update --init --depth 1
	git -C $(CUBE) submodule update --init --depth 1 \
		Drivers/CMSIS/Device/ST/STM32H7xx Drivers/STM32H7xx_HAL_Driver

# --- Board -----------------------------------------------------------------

# Several boards connected: make flash STLINK=<serial number>, from ls /dev/serial/by-id
OCD := $(OPENOCD) $(if $(STLINK),-c "adapter serial $(STLINK)") -f openocd/nucleo_h753zi.cfg

flash: $(ELF)
	$(OCD) -c "program $(ELF) verify reset exit"

erase:
	$(OCD) -c "init; reset halt; stm32h7x mass_erase 0; stm32h7x mass_erase 1; shutdown"

reset:
	$(OCD) -c "init; reset run; shutdown"

openocd:
	$(OCD)

# GDB starts OpenOCD itself through a pipe and stops it on exit
debug: $(ELF)
	OCD='$(OCD)' $(GDB) -q $(ELF) -x openocd/gdbinit -ex "flash-and-run"

attach: $(ELF)
	OCD='$(OCD)' $(GDB) -q $(ELF) -x openocd/gdbinit

monitor:
	@if command -v picocom >/dev/null; then picocom -b 115200 $(PORT); \
	elif command -v minicom >/dev/null; then minicom -D $(PORT) -b 115200; \
	else echo "install picocom or minicom"; exit 1; fi

# --- Host tests ------------------------------------------------------------

TEST_SRC := tests/host/test_audio.c src/audio/jitter_buffer.c src/audio/rtp_parse.c

$(BUILD)/test_audio_%: $(TEST_SRC) $(wildcard src/audio/*.h)
	@mkdir -p $(@D)
	$(HOSTCC) -DCPU_MHZ=$* -O2 -g -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined -Isrc/audio $(TEST_SRC) -lm -o $@

HOST_OPUS := $(OPUS_SRC:%.c=$(BUILD)/host/%.o)

$(BUILD)/host/%.o: %.c
	@mkdir -p $(@D)
	@$(HOSTCC) -O2 -g -w $(OPUS_FLAGS) -c $< -o $@

$(BUILD)/test_opus: tests/host/test_opus.c src/audio/jitter_buffer.c src/audio/opus_stream.c $(HOST_OPUS) $(wildcard src/audio/*.h)
	@mkdir -p $(@D)
	$(HOSTCC) -O2 -g -Wall -Wextra -Wno-missing-field-initializers -fsanitize=address,undefined -Isrc/audio -I$(OPUS_DIR)/include $(filter %.c,$^) $(HOST_OPUS) -lm -o $@

$(BUILD)/test_scope: tests/host/test_scope.c src/shell/scope.c src/shell/scope.h
	@mkdir -p $(@D)
	$(HOSTCC) -O2 -g -Wall -Wextra -fsanitize=address,undefined -Isrc/shell $(filter %.c,$^) -lm -o $@

$(BUILD)/test_http: tests/host/test_http.c src/web/http_parse.c src/web/http_parse.h
	@mkdir -p $(@D)
	$(HOSTCC) -O2 -g -Wall -Wextra -fsanitize=address,undefined -Isrc/web $(filter %.c,$^) -o $@

$(BUILD)/test_ptp: tests/host/test_ptp.c src/ptp/ptp_core.c src/ptp/ptp_core.h
	@mkdir -p $(@D)
	$(HOSTCC) -O2 -g -Wall -Wextra -fsanitize=address,undefined -Isrc/ptp $(filter %.c,$^) -lm -o $@

test: $(BUILD)/test_audio_480 $(BUILD)/test_audio_384 $(BUILD)/test_scope $(BUILD)/test_http $(BUILD)/test_ptp $(if $(filter 1,$(OPUS)),$(BUILD)/test_opus)
	./$(BUILD)/test_audio_480
	./$(BUILD)/test_audio_384
	./$(BUILD)/test_scope
	./$(BUILD)/test_http
	./$(BUILD)/test_ptp
	$(if $(filter 1,$(OPUS)),./$(BUILD)/test_opus)

# Whole firmware on an emulated board (https://renode.io)
emu: $(ELF)
ifneq ($(CPU_MHZ),480)
	$(error the emulated timers run at 240 MHz: use CPU_MHZ=480)
endif
	python3 tests/renode/run.py --renode $(RENODE) --keep $(BUILD)/renode

help:
	@echo "make              build $(ELF)"
	@echo "make GROUP=<ip> GROUP2=<ip>  build with default multicast groups (channels 1, 2)"
	@echo "make CLOCK=hse    run from the ST-LINK clock instead of the internal oscillator"
	@echo "make CPU_MHZ=384  run at 384 MHz instead of 480 (silicon revision Y)"
	@echo "make CODEC1=opus CODEC2=opus  Opus streams at power-up (default: l16)"
	@echo "make OPUS=0       build without the Opus decoder"
	@echo "make WEB=0        build without the web interface"
	@echo "make PTP=0        build without the PTP slave"
	@echo "make PTP_START=1  start the PTP slave at power-up (default: 'ptp on' in the shell)"
	@echo "make flash        program and run"
	@echo "make flash STLINK=<serial>  choose the board when several are connected"
	@echo "make erase        mass erase"
	@echo "make reset        reset the board"
	@echo "make debug        flash, stop in main() under GDB"
	@echo "make attach       attach GDB to the running firmware"
	@echo "make openocd      OpenOCD server alone (GDB on port 3333)"
	@echo "make monitor      debug shell, 115200 baud (PORT=$(PORT))"
	@echo "make test         host tests: audio core, scope, HTTP parser, PTP"
	@echo "make emu          end-to-end test in Renode (RENODE=<path>)"
	@echo "make submodules   fetch the dependencies"
	@echo "make clean"

-include $(OBJ:.o=.d)
