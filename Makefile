# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 The Bluebonnet authors
# Bluebonnet - firmware for the Radtel RT-880G
#   make sim        build the Mac simulator          (build/sim)
#   make run        build and start it
#   make fw         build the radio firmware         (build/rt880/bluebonnet.bin)
#   make toolchain  download the ARM compiler into toolchain/ (once)
#   make fw PHASE2_VOICE=1   with the Phase 2 (AMBE+2) voice decoder   (build/rt880-p2/bluebonnet.bin)
#   make web        the web tool's firmware and starter codeplug (web/firmware, web/starter.toml); serve web/
#   make gen        regenerate fonts, sounds and the built-in codeplug
#   make test-p25cc host tests of the P25 control-channel decoder (build/p25cc_host)
#   make test-p25vc host tests of the P25 voice-channel decoder (build/p25vc_host)
#   make test-p25p2 host tests of the P25 Phase 2 voice-channel decoder (build/p25p2_host)
#   make test-imbe  host tests of the IMBE voice decoder against mbelib (build/imbe_host)
#   make test-echo  host tests of speaking while sampling: echo canceller and interpolator (build/echo_host)
#   make test-conceal  voice frames that cannot be used: look-ahead against repeating (tools/conceal_eval.py)
# RADTEL_HOME holds the compiler, the Python environment and the chip library; BUILD is where outputs go.
# A second checkout (e.g. a git worktree) builds with: make RADTEL_HOME=/path/to/main/checkout
RADTEL_HOME ?= .
BUILD   ?= build
# PHASE2_VOICE=1 builds the AMBE+2 decoder in (P25 Phase 2 voice). Off by default and in every published
# binary: parts of AMBE+2 may still be patented (README, "Phase 2 voice"). The simulator and tests always have it.
PHASE2_VOICE ?= 0
PY      := $(RADTEL_HOME)/.venv/bin/python
ARM     := $(dir $(firstword $(wildcard $(RADTEL_HOME)/toolchain/*/bin/arm-none-eabi-gcc)))arm-none-eabi-
CORE    := $(wildcard core/*.c) $(wildcard core/gen/*.c) $(wildcard core/imbe/*.c)
CORE_H  := $(wildcard core/*.h) core/gen/sounds.h $(wildcard core/imbe/*.h)
WARN    := -Wall -Wextra -Wno-unused-parameter
# The only floating point is the voice decoder in core/imbe. Its results must be the same, bit for bit, on
# the radio and on the Mac ("imbe bench" compares a checksum): no fused multiply-add, and sqrt as one
# instruction (no errno, so no library call).
FLOAT   := -ffp-contract=off -fno-math-errno

# ---------------- generated sources ----------------
GEN := core/gen/fonts.c core/gen/sounds.c core/gen/codeplug_default.c
gen: $(GEN)
core/gen/fonts.c: tools/mkfont.py
	$(PY) tools/mkfont.py "assets/fonts/RobotoCondensed[wght].ttf" $@
# SOUNDS / SOUND_SRC: build with your own clip list and recordings (kept outside this repository)
SOUNDS    ?= assets/sounds/sounds.toml
SOUND_SRC ?= assets/sounds/src
core/gen/sounds.c: tools/mksounds.py $(SOUNDS) $(wildcard $(SOUND_SRC)/*)
	$(PY) tools/mksounds.py $(SOUNDS) $(SOUND_SRC) core/gen
core/gen/codeplug_default.c: codeplug/default.toml tools/bluebonnet.py
	$(PY) tools/bluebonnet.py codeplug build $< --c $@

# ---------------- simulator ----------------
SIM_SRC := $(wildcard port/sim/*.c)
sim: $(BUILD)/sim
$(BUILD)/sim: $(CORE) $(CORE_H) $(SIM_SRC) $(GEN)
	@mkdir -p $(BUILD)
	cc -std=gnu11 -O1 -g $(WARN) $(FLOAT) -Icore $(shell sdl2-config --cflags) $(CORE) $(SIM_SRC) \
	   $(shell sdl2-config --libs) -o $@
run: $(BUILD)/sim
	./$(BUILD)/sim

# ---------------- radio firmware ----------------
AT32    := $(RADTEL_HOME)/third_party/AT32F423_Firmware_Library/libraries
DEV     := $(AT32)/cmsis/cm4/device_support
CPU     := -mcpu=cortex-m4 -mthumb -mfpu=fpv4-sp-d16 -mfloat-abi=hard
FW_INC  := -Icore -Iport/rt880 -I$(AT32)/cmsis/cm4/core_support -I$(DEV) -I$(AT32)/drivers/inc
AUDIO_DAC ?= 1
FW_CFLAGS := $(CPU) -DAUDIO_DAC=$(AUDIO_DAC) -DPHASE2_VOICE=$(PHASE2_VOICE) -DAT32F423RCT7_7 -DUSE_STDPERIPH_DRIVER $(FW_INC) -Os -g -std=gnu11 $(WARN) \
             $(FLOAT) -ffunction-sections -fdata-sections
FW_CORE := $(if $(filter 1,$(PHASE2_VOICE)),$(CORE),$(filter-out core/imbe/ambe_deq.c core/imbe/ambe_tab.c,$(CORE)))
FW_SRC  := $(FW_CORE) $(wildcard port/rt880/*.c) $(DEV)/system_at32f423.c \
           $(addprefix $(AT32)/drivers/src/at32f423_,crm.c gpio.c usart.c spi.c dac.c misc.c adc.c tmr.c)
# each variant has its own objects (make does not see a changed -D)
FW_DIR  := $(BUILD)/rt880$(if $(filter 1,$(PHASE2_VOICE)),-p2,)
FW_OBJ  := $(addprefix $(FW_DIR)/,$(notdir $(FW_SRC:.c=.o))) $(FW_DIR)/startup.o
FW_BIN  := $(FW_DIR)/bluebonnet.bin
vpath %.c core core/gen core/imbe port/rt880 $(DEV) $(AT32)/drivers/src
# the decoder's inner loops are where the time goes: speed, not size, for that one file
# (and its loops as written: newlib-nano's memset and memcpy, which the compiler would call for the ones
# that clear or copy, work a byte at a time)
$(FW_DIR)/imbe_dec.o: FW_CFLAGS += -O2 -fno-tree-loop-distribute-patterns -Wdouble-promotion
# the echo canceller and the interpolator run once per sample inside the sampler's interrupt
$(FW_DIR)/echo.o $(FW_DIR)/pcmup.o: FW_CFLAGS += -O2 -Wdouble-promotion

fw: $(FW_BIN)

# ---------------------------------------------------------------- the compiler
# make toolchain: downloads the xPack GNU Arm toolchain this project is built with into toolchain/
XPACK_VER := 15.2.1-1.1
XPACK_OS  := $(if $(filter Darwin,$(shell uname -s)),darwin,linux)
XPACK_CPU := $(if $(filter arm64 aarch64,$(shell uname -m)),arm64,x64)
XPACK_TGZ := xpack-arm-none-eabi-gcc-$(XPACK_VER)-$(XPACK_OS)-$(XPACK_CPU).tar.gz
toolchain:
	@mkdir -p toolchain
	curl -fL --retry 3 -o toolchain/$(XPACK_TGZ) https://github.com/xpack-dev-tools/arm-none-eabi-gcc-xpack/releases/download/v$(XPACK_VER)/$(XPACK_TGZ)
	tar -xzf toolchain/$(XPACK_TGZ) -C toolchain
	@echo "toolchain ready: `ls -d toolchain/xpack-*/bin`"

# ---------------------------------------------------------------- the web tool's copies
FW_VERSION := $(shell sed -n 's/^\#define FW_VERSION "\(.*\)"/\1/p' core/app.h)
web: $(FW_BIN) codeplug/default.toml
	@mkdir -p web/firmware
	cp $(FW_BIN) web/firmware/bluebonnet-$(FW_VERSION).bin
	cp codeplug/default.toml web/starter.toml
	cp THIRD_PARTY_NOTICES.md web/THIRD_PARTY_NOTICES.md
	$(PY) -c "import hashlib,json,sys; b=open('$(FW_BIN)','rb').read(); json.dump({'name':'Bluebonnet','version':'$(FW_VERSION)','file':'bluebonnet-$(FW_VERSION).bin','size':len(b),'sha256':hashlib.sha256(b).hexdigest(),'phase2_voice':$(if $(filter 1,$(PHASE2_VOICE)),True,False)}, open('web/firmware/manifest.json','w'), indent=1)"
$(FW_DIR)/%.o: %.c $(CORE_H) $(wildcard port/rt880/*.h) $(GEN)
	@mkdir -p $(FW_DIR)
	$(ARM)gcc $(FW_CFLAGS) -c $< -o $@
$(FW_DIR)/startup.o: $(DEV)/startup/gcc/startup_at32f423.s
	@mkdir -p $(FW_DIR)
	$(ARM)gcc $(CPU) -c $< -o $@
$(FW_DIR)/bluebonnet.elf: $(FW_OBJ) port/rt880/app.ld
	$(ARM)gcc $(CPU) -T port/rt880/app.ld -Wl,--gc-sections -Wl,-Map=$(FW_DIR)/bluebonnet.map \
	   --specs=nano.specs --specs=nosys.specs -Wl,--no-warn-rwx-segments $(FW_OBJ) -o $@
	$(ARM)size $@
$(FW_BIN): $(FW_DIR)/bluebonnet.elf
	$(ARM)objcopy -O binary $< $@
	@ls -l $@

# ---------------- host tests ----------------
# The firmware's P25 control-channel decoder, built for the Mac and run over synthetic signals (and over
# the recordings in captures/ when they are there). p25cc_host FILE.u16 decodes a recording by hand.
P25CC_HOST := $(BUILD)/p25cc_host
$(P25CC_HOST): core/p25fe.c core/p25fe.h core/p25cc.c core/p25cc.h tools/tests/p25cc_host.c
	@mkdir -p $(BUILD)
	cc -std=gnu11 -O2 $(WARN) -Icore core/p25fe.c core/p25cc.c tools/tests/p25cc_host.c -o $@
test-p25cc: $(P25CC_HOST)
	$(PY) -m unittest tools/tests/test_p25cc.py

# The firmware's voice-channel decoder the same way, with its IMBE decoder behind it: p25vc_host FILE.u16
# lists every voice frame of a recording (tools/tests/p25vc_host.c says how), and
# tools/tests/p25vc_compare.py FILE.u16 ... holds it against tools/p25voice.py, one row per file.
P25VC_HOST := $(BUILD)/p25vc_host
$(P25VC_HOST): core/p25fe.c core/p25fe.h core/p25cc.c core/p25cc.h core/p25vc.c core/p25vc.h core/p25ecc.c core/p25ecc.h \
               tools/tests/p25vc_host.c $(wildcard core/imbe/*.c core/imbe/*.h)
	@mkdir -p $(BUILD)
	cc -std=gnu11 -O2 $(WARN) $(FLOAT) -Icore -Icore/imbe core/p25fe.c core/p25cc.c core/p25vc.c core/p25ecc.c core/imbe/imbe_dec.c \
	   core/imbe/imbe_tab.c tools/tests/p25vc_host.c -o $@
test-p25vc: $(P25VC_HOST)
	$(PY) -m unittest tools/tests/test_p25vc.py

# The firmware's Phase 2 voice-channel decoder the same way: p25p2_host -n WACN SYSID NAC -l LCH FILE.u16
# lists every burst and voice frame of a recording of a Phase 2 voice channel (tools/tests/p25p2_host.c says
# how); tools/tests/test_p25p2c.py holds it against tools/p25p2.py.
P25P2_HOST := $(BUILD)/p25p2_host
P25P2_SRC  := core/p25fe.c core/p25cc.c core/p25vc.c core/p25ecc.c core/p25p2.c core/imbe/imbe_dec.c core/imbe/imbe_tab.c \
              core/imbe/ambe_deq.c core/imbe/ambe_tab.c
$(P25P2_HOST): $(P25P2_SRC) $(wildcard core/*.h core/imbe/*.h) tools/tests/p25p2_host.c
	@mkdir -p $(BUILD)
	cc -std=gnu11 -O2 $(WARN) $(FLOAT) -Icore -Icore/imbe $(P25P2_SRC) tools/tests/p25p2_host.c -o $@
test-p25p2: $(P25P2_HOST)
	$(PY) -m unittest tools/tests/test_p25p2c.py

# The firmware's voice decoder next to unmodified mbelib (tools/tests/imbe_host.c says what it prints):
#   build/imbe_host crc                 the checksum "imbe bench" must print on the radio
#   build/imbe_host cmp -o out FILE.vec out_radio.wav and out_mbelib.wav (FILE.vec from tools/mkimbevec.py)
IMBE_HOST := $(BUILD)/imbe_host
MBELIB := tools/imbe/mbelib
$(IMBE_HOST): $(wildcard core/imbe/*.c core/imbe/*.h) tools/tests/imbe_host.c
	@mkdir -p $(BUILD)/mbelib
	cd $(BUILD)/mbelib && cc -std=gnu11 -O2 -w -c $(addprefix $(CURDIR)/$(MBELIB)/,imbe7200x4400.c ambe3600x2450.c mbelib.c ecc.c)
	cc -std=gnu11 -O2 $(WARN) -Wdouble-promotion $(FLOAT) -Icore/imbe -I$(MBELIB) core/imbe/imbe_dec.c core/imbe/imbe_tab.c \
	   core/imbe/ambe_deq.c core/imbe/ambe_tab.c core/imbe/imbe_vec.c tools/tests/imbe_host.c $(BUILD)/mbelib/*.o -lm -o $@
test-imbe: $(IMBE_HOST)
	$(PY) -m unittest tools/tests/test_imbe.py

# Speaking while sampling: the echo canceller, the interpolator, the voice decoder and the control-channel
# decoder around a model of the radio's audio wire (tools/tests/echo_host.c says what it prints).
ECHO_HOST := $(BUILD)/echo_host
$(ECHO_HOST): core/echo.c core/echo.h core/pcmup.c core/pcmup.h core/p25fe.c core/p25cc.c $(wildcard core/imbe/*.c core/imbe/*.h) tools/tests/echo_host.c
	@mkdir -p $(BUILD)
	cc -std=gnu11 -O2 $(WARN) -Wdouble-promotion $(FLOAT) -Icore -Icore/imbe core/echo.c core/pcmup.c core/p25fe.c core/p25cc.c \
	   core/imbe/imbe_dec.c core/imbe/imbe_tab.c core/imbe/imbe_vec.c tools/tests/echo_host.c -lm -o $@
test-echo: $(ECHO_HOST)
	$(PY) -m unittest tools/tests/test_echo.py

# Frames that cannot be used, made from the frames around them (imbe_conceal) against the standard's repeat:
# tools/conceal_eval.py prints the measures on the recordings in captures/, tools/smooth_eval.py what the
# standard's adaptive smoothing would add.
test-conceal:
	$(PY) -m unittest tools/tests/test_conceal.py

clean:
	rm -rf $(BUILD)
.PHONY: gen sim run fw web toolchain clean test-p25cc test-p25vc test-p25p2 test-imbe test-echo test-conceal
