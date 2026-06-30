# GB — Game Boy (DMG-01) emulator
# Build: `make`   Run: `./gb [rom.gb]`   Clean: `make clean`

CC      ?= cc
CFLAGS  += -std=c23 -Wall -Wextra -Wno-unused-parameter -Iinclude -MMD -MP
LDFLAGS +=

# SDL3 flags via pkg-config (SDL3 ships no *-config script, so pkgconf is needed).
# Install on macOS with: brew install sdl3 pkgconf
SDL_CFLAGS := $(shell pkg-config --cflags sdl3 2>/dev/null)
SDL_LIBS   := $(shell pkg-config --libs sdl3 2>/dev/null)

ifeq ($(strip $(SDL_LIBS)),)
$(warning SDL3 not found. On macOS run: brew install sdl3 pkgconf)
endif

CFLAGS  += $(SDL_CFLAGS)
LDFLAGS += $(SDL_LIBS)

# Debug build: `make DEBUG=1`
ifdef DEBUG
CFLAGS += -O0 -g -fsanitize=address,undefined
LDFLAGS += -fsanitize=address,undefined
else
CFLAGS += -O2
endif

# web.c is the Emscripten frontend (built by `make web`); exclude it from the
# native SDL build, which uses main.c as its frontend.
SRC       := $(filter-out src/web.c,$(wildcard src/*.c))
BUILD_DIR := build

# The Game Boy Camera webcam backend (camera_sdl.c) is portable SDL3 and is
# picked up by the wildcard above; camera.c falls back to a synthetic pattern
# when no webcam is present or permission is denied.
OBJ       := $(SRC:src/%.c=$(BUILD_DIR)/%.o)
DEP       := $(OBJ:.o=.d)
BIN       := gb

.PHONY: all clean run test-sm83 format web

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(OBJ) -o $@ $(LDFLAGS)

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

run: $(BIN)
	./$(BIN) $(ROM)

# SM83 single-step CPU tests (data is user-supplied & gitignored; clone
# github.com/SingleStepTests/sm83 into tests/sm83-data). Links only cpu.c against
# the runner's flat MMU — no SDL. `make DEBUG=1 test-sm83` adds ASan/UBSan.
# Override the data dir with SM83_DIR=..., or one opcode with FILTER="cb 7c".
SM83_DIR ?= tests/sm83-data/v1
TEST_CFLAGS := -std=c23 -Wall -Wextra -Wno-unused-parameter -Iinclude
ifdef DEBUG
TEST_CFLAGS += -O0 -g -fsanitize=address,undefined
else
TEST_CFLAGS += -O2
endif

test-sm83: src/cpu.c tests/sm83_runner.c
	$(CC) $(TEST_CFLAGS) $^ -o sm83_test
	./sm83_test $(SM83_DIR) $(FILTER)

# Run the c-sp/game-boy-test-roms aggregator (Mooneye + Blargg + acid screenshots)
# and print a pass/fail summary ending with the list of failures. The ROM set is
# gitignored and user-supplied; see tests/run-test-roms.sh for the download command.
# Override the ROM dir with ROMS=/path: `make test-roms ROMS=/path/to/game-boy-test-roms`.
test-roms: $(BIN)
	tests/run-test-roms.sh $(ROMS)

# Run clang-format over C sources touched in the current diff (changes vs HEAD,
# both staged and unstaged, plus new untracked files). Run before every commit.
# Vendored third-party sources (puff.*) are excluded to preserve upstream style.
format:
	@files=$$( { git diff --name-only --diff-filter=ACMR HEAD -- '*.c' '*.h'; \
	             git ls-files --others --exclude-standard -- '*.c' '*.h'; } \
	           | sort -u | grep -v -e 'src/puff\.c' -e 'include/puff\.h'); \
	if [ -z "$$files" ]; then \
	  echo "format: no changed C files"; \
	else \
	  echo "$$files" | xargs clang-format -i && echo "formatted:\n$$files"; \
	fi

# WebAssembly build (Emscripten). Requires the emsdk on PATH (`emcc`). The web
# frontend is web.c instead of main.c; the SDL keymap parser (config.c) and the
# SDL camera backend (camera_sdl.c) are native-only, so all three are excluded.
# SINGLE_FILE base64-embeds the wasm into
# gb.js, and the build is a classic (non-ES6-module) script, so the page runs
# straight from the filesystem (file://) — no server required. Serving over
# http:// still works and is needed only for IndexedDB persistence on Chrome.
#   make web   then open web/index.html directly, or: python3 -m http.server -d web
# STACK_SIZE is raised above Emscripten's 64 KB default because state_load keeps a
# whole GB struct (~172 KB) on the stack; the native 8 MB stack absorbs it freely.
EMCC    ?= emcc
WEB_SRC := $(filter-out src/main.c src/config.c src/camera_sdl.c,$(wildcard src/*.c))
WEB_OUT := web/gb.js

web:
	$(EMCC) $(WEB_SRC) -Iinclude -std=c23 -O2 \
	  -sMODULARIZE=1 -sEXPORT_NAME=GbModule -sSINGLE_FILE=1 \
	  -sALLOW_MEMORY_GROWTH=1 -sFORCE_FILESYSTEM=1 -sSTACK_SIZE=1MB \
	  -sEXPORTED_RUNTIME_METHODS=ccall,cwrap,FS,UTF8ToString,HEAPU8,HEAPU32,HEAPF32 \
	  -sEXPORTED_FUNCTIONS=_malloc,_free \
	  -o $(WEB_OUT)

clean:
	rm -rf $(BUILD_DIR) $(BIN) sm83_test src/*.o src/*.d web/gb.js web/gb.wasm

-include $(DEP)
