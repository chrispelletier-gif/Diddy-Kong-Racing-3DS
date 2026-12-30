# The host build as the console's code: the game and the renderer compiled and linked by devkitARM's GCC with the 3DS's
# flags, the system parts and the C library by Ubuntu's ARM compiler (gcc-arm-linux-gnueabihf). Run from port/ by
# hot_order.py; not a build of its own.
include Makefile

# The host build's counting tools would sit in the hot functions.
COUNTERS := -DPORT_CENSUS_SITES=1 -DPORT_OCCL_COUNT=1 -DPORT_OBJ_VIEW_COUNT=1 -DPORT_TRACK_TILES_COUNT=1 \
            -DPORT_KART_KIT_COUNT=1 -DPORT_BREAK_COUNT=1
SECTIONS := -ffunction-sections -DDKR_HOT_ORDER=1
GAME_CFLAGS := $(filter-out $(COUNTERS),$(GAME_CFLAGS)) $(SECTIONS)
PORT_CFLAGS := $(filter-out $(COUNTERS),$(PORT_CFLAGS)) $(SECTIONS)

GCC_LIB := /usr/lib/gcc-cross/arm-linux-gnueabihf/$(shell arm-linux-gnueabihf-gcc -dumpversion)
SYS_LIB := /usr/arm-linux-gnueabihf/lib

.PHONY: game_objs sys_objs link
game_objs: $(GAME_OBJS) $(PORT_GAME_OBJS)
sys_objs: $(PORT_SYS_OBJS)
link:
	@$(CC) $(ARCH) -B$(LD_DIR) $(OPT_FLAGS) $(COMMON_FLAGS) $(SECTIONS) -flto-partition=one -nostdlib -nostartfiles \
		-Wl,-m,armelf_linux_eabi -Wl,-dynamic-linker,/lib/ld-linux-armhf.so.3 -Wl,--gc-sections \
		-Wl,--unresolved-symbols=ignore-all $(foreach f,$(RECORD_WRAPS),-Wl,--wrap=gfxb_$(f)) \
		$(SYS_LIB)/crt1.o $(SYS_LIB)/crti.o $(GCC_LIB)/crtbegin.o \
		$(GAME_OBJS) $(PORT_GAME_OBJS) $(PORT_SYS_OBJS) -L$(SYS_LIB) -L$(GCC_LIB) -lm -lpthread -lc -lgcc -lgcc_s \
		$(GCC_LIB)/crtend.o $(SYS_LIB)/crtn.o -o $(BUILD_DIR)/dkr
