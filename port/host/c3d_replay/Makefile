# The backend replay (roadmap P56 package D2): port/3ds/gfx_c3d.c and the real citro3d, built for the PC (32-bit, like
# the host build) to play record files of the host build's backend calls. port/tools/backend_replay.py fetches the
# sources and runs this; by hand:
#
#   make -C port/host/c3d_replay DEPS=/path/to/deps OUT=/tmp/replay-head [PORT=/other/checkout/port]
#
# BACKEND_EXTRA=-DPORT_RELEASE=1 builds the backend as a player's build has it (port/tools/release_switch_check.py).
#
# DEPS holds checkouts of libctru, citro3d and picasso at the versions the 3DS build's devkitARM image ships
# (backend_replay.py's DEPS table) and a picasso built from its source (DEPS/picasso/picasso). PORT is the port
# directory whose backend (3ds/gfx_c3d.c, gpu_cuts.inc, the shaders and src/ headers) is replayed: another commit's
# checkout to compare two commits. The harness itself (this directory) always comes from this checkout.

DEPS ?= $(error set DEPS to the directory with libctru, citro3d and picasso)
OUT  ?= build
HERE := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
PORT ?= $(abspath $(HERE)/../..)

CTRU    := $(DEPS)/libctru/libctru
C3D     := $(DEPS)/citro3d
PICASSO := $(DEPS)/picasso/picasso

CC := gcc
# The host build's float settings, and the port's: unsigned char as on ARM, no strict aliasing, wrapping integers.
ARCH   := -m32 -msse2 -mfpmath=sse
CFLAGS := $(ARCH) -std=gnu11 -O2 -g -fno-math-errno -funsigned-char -fno-strict-aliasing -fwrapv -fno-common \
          -D__3DS__ -DARM11 -I$(HERE)shim -I$(CTRU)/include -I$(C3D)/include -w
BACKEND_CFLAGS := $(CFLAGS) -DPORT_NATIVE_OPS=1 -I$(PORT)/include -I$(PORT)/src -I$(OUT)/shader \
                  -DDKR_BACKEND_REPLAY=1 -DPORT_VERSION=\"replay\" -DPORT_BUILD_VERSION=\"replay\" -DPORT_BUILD_COMMIT=\"replay\" $(BACKEND_EXTRA)
HARNESS_CFLAGS := $(CFLAGS) -I$(PORT)/src -I$(HERE)

C3D_SRC  := $(wildcard $(C3D)/source/*.c) $(wildcard $(C3D)/source/maths/*.c)
CTRU_SRC := $(CTRU)/source/gpu/gpu.c $(CTRU)/source/gpu/shaderProgram.c $(CTRU)/source/gpu/shbin.c

C3D_OBJS  := $(patsubst $(C3D)/source/%.c,$(OUT)/citro3d/%.o,$(C3D_SRC))
CTRU_OBJS := $(patsubst $(CTRU)/source/gpu/%.c,$(OUT)/ctru/%.o,$(CTRU_SRC))
HARNESS_OBJS := $(OUT)/harness/replay.o $(OUT)/harness/stubs_ctru.o $(OUT)/harness/stubs_plat.o
# The GS hang ladder's blob (P65 rank 4) only where PORT has it (a base checkout from before it doesn't).
# GS freeze test 2 adds P60 D's sprite shaders to it (steps 7-9).
GSL_SRC := $(if $(wildcard $(PORT)/3ds/gsl_n.v.pica),$(PORT)/3ds/gsl_n.v.pica $(PORT)/3ds/gsl_p.v.pica \
             $(PORT)/3ds/gsl_p.g.pica $(PORT)/3ds/gsl_t.v.pica $(PORT)/3ds/gsl_t.g.pica \
             $(wildcard $(PORT)/3ds/sprite.v.pica $(PORT)/3ds/sprite.g.pica))
GSL_OBJ := $(if $(GSL_SRC),$(OUT)/shader/gsl_shbin.o)
GSL_HDR := $(if $(GSL_SRC),$(OUT)/shader/gsl_shbin.h)
BACKEND_OBJS := $(OUT)/backend/gfx_c3d.o $(OUT)/shader/shader_shbin.o $(GSL_OBJ)

# As the 3DS build links (port/Makefile): the backend's own wrap of citro3d's settings writer (gpu_cuts.inc) and of
# libctru's screen calls; the GPU queue's run is a stub here.
WRAPS := C3Di_UpdateContext gxCmdQueueRun gfxGetFramebuffer gfxScreenSwapBuffers
LDFLAGS := $(ARCH) $(foreach f,$(WRAPS),-Wl,--wrap=$(f))

.PHONY: all
all: $(OUT)/c3d_replay

$(OUT)/c3d_replay: $(HARNESS_OBJS) $(BACKEND_OBJS) $(C3D_OBJS) $(CTRU_OBJS)
	$(CC) $(LDFLAGS) $^ -lm -o $@

$(OUT)/citro3d/%.o: $(C3D)/source/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/ctru/%.o: $(CTRU)/source/gpu/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/harness/%.o: $(HERE)%.c $(HERE)replay.h $(HERE)record_format.h $(PORT)/src/gfx/gfx_backend.h
	@mkdir -p $(dir $@)
	$(CC) $(HARNESS_CFLAGS) -c $< -o $@

$(OUT)/backend/gfx_c3d.o: $(PORT)/3ds/gfx_c3d.c $(wildcard $(PORT)/3ds/*.inc $(PORT)/3ds/*.h) $(OUT)/shader/shader_shbin.h \
                         $(GSL_HDR)
	@mkdir -p $(dir $@)
	$(CC) $(BACKEND_CFLAGS) -c $< -o $@

# The vertex shaders, assembled as the 3DS build does (port/3ds/rules.mk), into a C array instead of bin2s's assembly.
# The sprite table, slim track, waves, two-matrix and water shaders only where the port has them (a base build from
# before them), in rules.mk's order (the DVLE numbers gfx_c3d.c expects).
$(OUT)/shader/shader.shbin: $(PORT)/3ds/shader.v.pica $(PORT)/3ds/transform.v.pica $(PORT)/3ds/sprite.v.pica \
                           $(PORT)/3ds/sprite.g.pica $(wildcard $(PORT)/3ds/sprite_table.v.pica) $(wildcard $(PORT)/3ds/interp.v.pica) \
                           $(wildcard $(PORT)/3ds/track.v.pica) $(wildcard $(PORT)/3ds/waves.v.pica) \
                           $(wildcard $(PORT)/3ds/transform2.v.pica) $(wildcard $(PORT)/3ds/water.v.pica)
	@mkdir -p $(dir $@)
	$(PICASSO) -o $@ $^

$(OUT)/shader/shader_shbin.c $(OUT)/shader/shader_shbin.h: $(OUT)/shader/shader.shbin
	python3 $(HERE)bin2c.py $< $(OUT)/shader/shader_shbin

$(OUT)/shader/shader_shbin.o: $(OUT)/shader/shader_shbin.c
	$(CC) $(ARCH) -c $< -o $@

# The GS hang ladder's own blob (P65 rank 4, port/3ds/rules.mk GSL_SRC); never bound in a replay.
$(OUT)/shader/gsl.shbin: $(GSL_SRC)
	@mkdir -p $(dir $@)
	$(PICASSO) -o $@ $^

$(OUT)/shader/gsl_shbin.c $(OUT)/shader/gsl_shbin.h: $(OUT)/shader/gsl.shbin
	python3 $(HERE)bin2c.py $< $(OUT)/shader/gsl_shbin

$(OUT)/shader/gsl_shbin.o: $(OUT)/shader/gsl_shbin.c
	$(CC) $(ARCH) -c $< -o $@
