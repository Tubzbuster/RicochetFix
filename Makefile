# RicochetFix - build with MinGW-w64 (32-bit, the games are 32-bit).
#   make            -> build/winmm.dll
#   make dist       -> build/RicochetFix-<version>.zip
CROSS   ?= i686-w64-mingw32-
CC      = $(CROSS)gcc
PYTHON  ?= python3
VERSION := $(shell sed -n 's/^\#define RF_VERSION "\(.*\)"/\1/p' src/rf.h)

CFLAGS  = -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type \
          -fno-strict-aliasing -DWINVER=0x0601 -D_WIN32_WINNT=0x0601
LDFLAGS = -shared -static -static-libgcc -s -Wl,--enable-stdcall-fixup \
          -Wl,--subsystem,windows
LIBS    = -luser32 -lgdi32 -lversion

SRCS = src/main.c src/proxy.c src/window.c src/present.c src/gpu.c src/border.c src/ddraw_hooks.c src/iat.c src/config.c src/log.c
GEN  = src/proxy_names.h src/proxy_stubs.S src/proxy.def

all: build/winmm.dll

src/shaders_gen.h: shaders/rf.hlsl tools/embed_shaders.py
	$(PYTHON) tools/embed_shaders.py

$(GEN): tools/gen_proxy.py src/winmm_exports.txt src/ddraw_exports.txt
	$(PYTHON) tools/gen_proxy.py

build/winmm.dll: $(SRCS) src/rf.h src/shaders_gen.h $(GEN)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) src/proxy_stubs.S src/proxy.def $(LDFLAGS) $(LIBS)

dist: build/winmm.dll
	@rm -rf build/dist && mkdir -p build/dist
	cp build/winmm.dll RicochetFix.ini LICENSE-THIRD-PARTY.md build/dist/
	cp dist/README.txt build/dist/RicochetFix-README.txt
	cd build/dist && zip -q -r ../RicochetFix-$(VERSION).zip .
	@echo "build/RicochetFix-$(VERSION).zip"

# stand-in game for testing (see tests/fakegame.c)
fakegame: build/test/fakegame.exe

build/test/fakegame.exe: tests/fakegame.c
	@mkdir -p build/test
	$(CC) -O2 -Wall -mwindows -o $@ $< -lddraw -lwinmm -lgdi32 -luser32

clean:
	rm -rf build

.PHONY: all dist clean fakegame
