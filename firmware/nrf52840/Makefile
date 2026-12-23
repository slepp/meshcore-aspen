.DEFAULT_GOAL := build
ROOT := $(abspath ../..)
BUILD := $(CURDIR)/.build
UPSTREAM := $(BUILD)/upstream
SOURCE ?= $(ROOT)/.tmp/onchip-upstream
PIO ?= pio
PIO_JOBS ?= 2
PYTHON ?= python3
ENV ?= nrfmast_rx
LUA_ARCHIVE ?=
PORT ?=
RECORD ?=
UF2_MOUNT ?=
CXX ?= c++
CC ?= cc
FRAMEWORK ?= $(HOME)/.platformio/packages/framework-arduinoadafruitnrf52
ARM_SIZE ?= $(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-size
ARM_NM ?= $(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-nm
ARM_OBJCOPY ?= $(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-objcopy
NRFUTIL ?= $(HOME)/.platformio/packages/tool-adafruit-nrfutil/adafruit-nrfutil.py
UPLOAD_ENV = $(if $(filter upload-rf,$@),$(if $(filter nrfmast_rx,$(ENV)),nrfmast,$(ENV)),nrfmast_rx)

.PHONY: prepare baseline build size test native-test
prepare:
	$(PYTHON) prepare.py --source "$(SOURCE)" --output "$(UPSTREAM)"

baseline: prepare
	$(PIO) run -d "$(UPSTREAM)" -e nrfmast_baseline -j $(PIO_JOBS)
	$(ARM_OBJCOPY) -O binary "$(UPSTREAM)/.pio/build/nrfmast_baseline/firmware.elf" \
		"$(UPSTREAM)/.pio/build/nrfmast_baseline/firmware.bin"
	$(MAKE) size ENV=nrfmast_baseline

build: prepare
	TMPDIR="$(BUILD)" $(PIO) run -d "$(UPSTREAM)" -e "$(ENV)" -j $(PIO_JOBS) -t buildprog -t create_uf2
	$(ARM_OBJCOPY) -O binary "$(UPSTREAM)/.pio/build/$(ENV)/firmware.elf" \
		"$(UPSTREAM)/.pio/build/$(ENV)/firmware.bin"
	$(MAKE) size
	@if test "$(ENV)" = nrfmast_fleet_lua || test "$(ENV)" = nrfmast_solar_lua; then $(MAKE) parser-stack-check; fi

.PHONY: parser-stack-check
parser-stack-check:
	$(PYTHON) parser_stack.py --build "$(UPSTREAM)/.pio/build/$(ENV)" \
		--lua-config "$(UPSTREAM)/lib/OnchipLua/luaconf.h"

.PHONY: lua-probe
lua-probe: prepare
	@test -f "$(LUA_ARCHIVE)" || { echo "Set LUA_ARCHIVE to the Lua 5.5.1 source archive (verified SHA-256)." >&2; exit 1; }
	$(PYTHON) lua_probe.py --archive "$(LUA_ARCHIVE)"
	$(MAKE) build ENV=nrfmast_lua_probe

# Production Lua images keep headroom under the Legacy DFU limit and stay free of
# the newlib engines and C++ error machinery that PineLibc.cpp and the command
# text code avoid: wide-character scanf tables, the floating-point scanf engine,
# C++ exception unwinding and the std::string error paths.
ifneq ($(filter nrfmast_fleet_lua nrfmast_solar_lua,$(ENV)),)
SIZE_GUARD := --reserve 8192 $(addprefix --forbid ,_jp2uc_l __ssvfscanf_r __gxx_personality_v0 \
	_ZSt19__throw_logic_errorPKc _ZSt20__throw_length_errorPKc)
endif
size:
	$(PYTHON) memory.py --size "$(ARM_SIZE)" --nm "$(ARM_NM)" $(SIZE_GUARD) \
		"$(UPSTREAM)/.pio/build/$(ENV)/firmware.elf"

test: prepare
	PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -m unittest discover -s tests -p 'test_*.py'
	$(MAKE) native-test
	$(MAKE) backend-test
	$(MAKE) peer-link-test
	$(MAKE) room-test

.PHONY: backend-test
backend-test:
	@mkdir -p "$(NATIVE)"
	TMPDIR="$(NATIVE)" $(CC) -std=gnu11 -O1 -g $(SANITIZE) \
		-Itests/seams/flash -I"$(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs" \
		-I"$(FRAMEWORK)/libraries/InternalFileSytem/src/flash" \
		tests/note_backend.c "$(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs.c" \
		"$(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs_util.c" \
		"$(FRAMEWORK)/libraries/InternalFileSytem/src/flash/flash_cache.c" \
		-o "$(NATIVE)/note-backend"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/note-backend"

CRYPTO := $(UPSTREAM)/.pio/libdeps/nrfmast_baseline/Crypto
LPP ?= $(UPSTREAM)/.pio/libdeps/nrfmast_fleet_lua/CayenneLPP/src
NATIVE := $(BUILD)/native
NATIVE_FLAGS := -std=c++17 -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-reorder \
	-ffunction-sections -fdata-sections -DMAX_CONTACTS=8 -DMAX_CONNECTIONS=1 \
	-Itests/seams -I. -I../esp32 -I../runtime -I../shared -I$(UPSTREAM)/examples/nrfmast -I$(UPSTREAM)/src -I$(UPSTREAM)/lib/ed25519 -I$(CRYPTO)
NATIVE_FLAGS += -I$(FRAMEWORK)/libraries/Adafruit_LittleFS/src
SANITIZE ?= -fsanitize=address,undefined -fno-omit-frame-pointer
.PHONY: peer-link-test
peer-link-test:
	@mkdir -p "$(NATIVE)"
	TMPDIR="$(NATIVE)" $(CXX) -std=c++11 -O1 -g -Wall -Wextra -Werror $(SANITIZE) \
		-I. -I../shared tests/peer_link.cpp PinePeerLink.cpp -o "$(NATIVE)/peer-link"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/peer-link"

.PHONY: room-test
ROOM_LPP = $(if $(wildcard $(LPP)/CayenneLPP.h),$(LPP),$(UPSTREAM)/.pio/libdeps/nrfmast_baseline/CayenneLPP/src)
ROOM_FLAGS = -std=c++17 -O1 -g $(SANITIZE) -ffunction-sections -fdata-sections \
	-DNRF52_PLATFORM=1 -DNRFMAST_PRODUCTION_LUA=1 -DNRFMAST_RF_ENABLED=1 \
	-DPINE_ROOM_CLIENTS=4 -DPINE_ROOM_POSTS=8 -DPINE_ROOM_REGIONS=8 -DPINE_ROOM_PACKETS=6 \
	-Itests/room-seams -I../esp32/tests/seams -I. -I$(UPSTREAM)/examples/nrfmast \
	-I$(UPSTREAM)/src -I$(UPSTREAM)/lib/ed25519 -I$(CRYPTO) -I$(ROOM_LPP) \
	-include Arduino.h -include tests/room-seams/InternalFileSystem.h
room-test: $(NATIVE_OBJECTS)
	@mkdir -p "$(NATIVE)"
	TMPDIR="$(NATIVE)" $(CXX) $(ROOM_FLAGS) tests/room.cpp tests/packet_hooks.cpp PineRoom.cpp SharedRadio.cpp \
		$(UPSTREAM)/examples/nrfmast/room/*.cpp \
		$(addprefix $(UPSTREAM)/src/,$(addsuffix .cpp,$(CORE_UNITS))) \
		$(UPSTREAM)/src/helpers/ConfigSerializer.cpp $(UPSTREAM)/src/helpers/CommonGpsPrefs.cpp $(UPSTREAM)/src/helpers/CommonRadioPrefs.cpp \
		$(UPSTREAM)/src/helpers/DynamicConfigSerializer.cpp $(UPSTREAM)/src/helpers/TransportKeyStore.cpp \
		$(UPSTREAM)/src/helpers/IdentityStore.cpp $(ROOM_LPP)/CayenneLPP.cpp \
		$(if $(wildcard $(ROOM_LPP)/CayenneLPPPolyline.cpp),$(ROOM_LPP)/CayenneLPPPolyline.cpp) \
		$(UPSTREAM)/src/helpers/AdvertDataHelpers.cpp $(UPSTREAM)/src/helpers/TxtDataHelpers.cpp \
		$(addprefix $(NATIVE)/crypto/,$(addsuffix .o,$(CRYPTO_UNITS))) \
		$(addprefix $(NATIVE)/ed/,$(addsuffix .o,$(ED_UNITS))) \
		-Wl,--gc-sections -pthread -o "$(NATIVE)/room"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/room"

CRYPTO_UNITS := AES128 AESCommon BlockCipher Crypto Hash SHA256 SHA512 Ed25519 Curve25519 BigNumberUtil
ED_UNITS := add_scalar fe ge key_exchange keypair sc sha512 sign verify
CORE_UNITS := Dispatcher Mesh Packet Identity Utils
HELPER_UNITS := AdvertDataHelpers BaseChatMesh TxtDataHelpers StaticPoolPacketManager TransportKeyStore IdentityStore
NATIVE_OBJECTS := $(addprefix $(NATIVE)/crypto/,$(addsuffix .o,$(CRYPTO_UNITS))) \
	$(addprefix $(NATIVE)/ed/,$(addsuffix .o,$(ED_UNITS))) \
	$(addprefix $(NATIVE)/core/,$(addsuffix .o,$(CORE_UNITS))) \
	$(addprefix $(NATIVE)/helpers/,$(addsuffix .o,$(HELPER_UNITS))) $(NATIVE)/note-lfs.o $(NATIVE)/note-lfs-util.o

native-test:
	@test -f "$(CRYPTO)/AES128.cpp" || $(MAKE) baseline
	$(MAKE) "$(NATIVE)/test"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/test"

$(NATIVE)/crypto/%.o: $(CRYPTO)/%.cpp
	@mkdir -p "$(@D)"
	$(CXX) $(NATIVE_FLAGS) -MMD -MP -c "$<" -o "$@"
$(NATIVE)/ed/%.o: $(UPSTREAM)/lib/ed25519/%.c
	@mkdir -p "$(@D)"
	$(CC) -O1 -g -DED25519_NO_SEED -MMD -MP -c "$<" -o "$@"
$(NATIVE)/core/%.o: $(UPSTREAM)/src/%.cpp
	@mkdir -p "$(@D)"
	$(CXX) $(NATIVE_FLAGS) $(SANITIZE) -MMD -MP -c "$<" -o "$@"
$(NATIVE)/helpers/%.o: $(UPSTREAM)/src/helpers/%.cpp
	@mkdir -p "$(@D)"
	$(CXX) $(NATIVE_FLAGS) $(SANITIZE) -MMD -MP -c "$<" -o "$@"
$(NATIVE)/helpers/IdentityStore.o: NATIVE_FLAGS += -include Arduino.h
$(NATIVE)/note-lfs.o: $(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs.c
	@mkdir -p "$(@D)"
	$(CC) -O1 -g $(SANITIZE) -c "$<" -o "$@"
$(NATIVE)/note-lfs-util.o: $(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs_util.c
	@mkdir -p "$(@D)"
	$(CC) -O1 -g $(SANITIZE) -c "$<" -o "$@"
$(NATIVE)/test: PineEthernetCompanion.h tests/ethernet-seams/rtos.h tests/seams/EthernetClock.h $(UPSTREAM)/src/helpers/ethernet/SerialEthernetInterface.h tests/native.cpp tests/note_journal.cpp ../runtime/AdaptiveAdmission.h CommandBot.cpp CommandBot.h RuntimeConfig.cpp RuntimeConfig.h SharedRadio.cpp SharedRadio.h NoteStore.cpp NoteStore.h NoteJournal.cpp NoteJournal.h NotePartition.cpp NotePartition.h NoteDiagnostics.h BleConfig.cpp BleConfig.h CompanionInterface.cpp CompanionInterface.h CompanionStore.cpp CompanionStore.h $(UPSTREAM)/src/helpers/ethernet/SerialEthernetInterface.cpp $(NATIVE_OBJECTS)
	$(CXX) -Itests/ethernet-seams $(NATIVE_FLAGS) $(SANITIZE) -include tests/seams/EthernetClock.h -pthread -Wl,--gc-sections \
		tests/native.cpp tests/note_journal.cpp CommandBot.cpp RuntimeConfig.cpp SharedRadio.cpp NoteStore.cpp NoteJournal.cpp NotePartition.cpp BleConfig.cpp CompanionInterface.cpp CompanionStore.cpp $(UPSTREAM)/src/helpers/ethernet/SerialEthernetInterface.cpp $(NATIVE_OBJECTS) -o "$@"

-include $(wildcard $(NATIVE)/*/*.d)

.PHONY: companion-state-test
COMPANION_FLAGS = -Itests/lua-seams -I$(ROOT)/.tmp/native-test-deps/base64/src $(NATIVE_FLAGS) $(SANITIZE) -DMAX_GROUP_CHANNELS=4 -pthread -MMD -MP
$(NATIVE)/companion/%.o: %.cpp CompanionStore.h
	@mkdir -p "$(@D)"
	TMPDIR="$(NATIVE)" $(CXX) $(COMPANION_FLAGS) -DNRFMAST_PRODUCTION_LUA=1 -c "$<" -o "$@"
$(NATIVE)/companion/BaseChatMesh.o: $(UPSTREAM)/src/helpers/BaseChatMesh.cpp
	@mkdir -p "$(@D)"
	TMPDIR="$(NATIVE)" $(CXX) $(COMPANION_FLAGS) -c "$<" -o "$@"
companion-state-test: $(NATIVE_OBJECTS) $(NATIVE)/companion/CompanionStore.o \
		$(NATIVE)/companion/PineFilesystem.o $(NATIVE)/companion/PineMetadata.o $(NATIVE)/companion/BaseChatMesh.o
	TMPDIR="$(NATIVE)" $(CXX) $(COMPANION_FLAGS) -Wl,--gc-sections \
		tests/companion_state.cpp CommandBot.cpp RuntimeConfig.cpp SharedRadio.cpp NoteStore.cpp \
		NoteJournal.cpp NotePartition.cpp BleConfig.cpp CompanionInterface.cpp \
		$(filter-out $(NATIVE)/helpers/BaseChatMesh.o,$(NATIVE_OBJECTS)) \
		$(NATIVE)/companion/*.o -o "$(NATIVE)/companion-state"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/companion-state"

.PHONY: production-lua-test production-lua-radio-test production-lua-source-parser-test
LUA_NATIVE := $(UPSTREAM)/lib/OnchipLua
LUA_UNITS := lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes lparser lstate lstring ltable ltm lundump lvm lzio lauxlib
LUA_HOST_ABI := -m32 -malign-double -idirafter /usr/include/x86_64-linux-gnu
LUA_TEST_FLAGS := $(LUA_HOST_ABI) -O1 -g \
	-ffunction-sections -fdata-sections -DMESHCORE_ONCHIP_BOT=1 \
	-DONCHIP_BOT_COMPACT_PROFILE=1 -DONCHIP_BOT_JOB_LIMIT=2 -DONCHIP_BOT_WASM=0 -DONCHIP_BOT_HTTPS=0 \
	-I../esp32 -I../runtime -I../shared -I$(UPSTREAM)/src -I$(LUA_NATIVE)
LUA_TEST_OBJECTS := $(addprefix $(NATIVE)/lua/,$(addsuffix .o,$(LUA_UNITS)))
$(NATIVE)/lua/%.o: $(LUA_NATIVE)/%.c $(LUA_NATIVE)/luaconf.h $(LUA_NATIVE)/lua.h
	@mkdir -p "$(@D)"
	TMPDIR="$(NATIVE)" $(CC) -std=c11 $(LUA_TEST_FLAGS) -c "$<" -o "$@"
production-lua-test: $(LUA_TEST_OBJECTS)
	TMPDIR="$(NATIVE)" $(CXX) -std=c++17 $(LUA_TEST_FLAGS) -DONCHIP_BOT_VM_TEST=1 -DONCHIP_BOT_HEAP_MODEL=1 \
		tests/lua_vm.cpp ../runtime/BotVm.cpp $(LUA_NATIVE)/hlua_core.cpp ../runtime/BotUtilities.cpp ../runtime/BotTypes.cpp ../runtime/BotRegistry.cpp \
		$(LUA_TEST_OBJECTS) -Wl,--gc-sections -lm -pthread -o "$(NATIVE)/lua-vm"
	"$(NATIVE)/lua-vm"
	TMPDIR="$(NATIVE)" $(CXX) -std=c++17 $(LUA_TEST_FLAGS) -DNRFMAST_PRODUCTION_LUA=1 \
		-Itests/lua-seams -Iplatform -Itests/seams -I../esp32/tests/seams -I. \
		-I$(CRYPTO) -I$(UPSTREAM)/lib/ed25519 -I$(FRAMEWORK)/libraries/Adafruit_LittleFS/src \
		tests/lua_storage.cpp PineFilesystem.cpp PineMetadata.cpp \
		../runtime/BotWorker.cpp ../runtime/BotStore.cpp ../runtime/BotTimers.cpp ../runtime/BotReminders.cpp \
		../runtime/BotVm.cpp $(LUA_NATIVE)/hlua_core.cpp ../runtime/BotUtilities.cpp ../runtime/BotTypes.cpp ../runtime/BotRegistry.cpp \
		../runtime/BotSettings.cpp ../runtime/BotNetworkConfig.cpp ../runtime/BotHttps.cpp \
		$(UPSTREAM)/src/Utils.cpp $(CRYPTO)/SHA256.cpp $(CRYPTO)/Hash.cpp $(CRYPTO)/Crypto.cpp \
		$(LUA_TEST_OBJECTS) $(NATIVE)/lua-lfs.o $(NATIVE)/lua-lfs-util.o -Wl,--gc-sections,--wrap=calloc -lm -pthread -o "$(NATIVE)/lua-storage"
	"$(NATIVE)/lua-storage"

production-lua-radio-test: $(NATIVE)/crypto/SHA256.o $(NATIVE)/crypto/Hash.o $(NATIVE)/crypto/Crypto.o
	TMPDIR="$(NATIVE)" $(CXX) -std=c++17 -O1 -g $(SANITIZE) -ffunction-sections -fdata-sections -DNRFMAST_PRODUCTION_LUA=1 -DNRFMAST_RF_ENABLED=1 \
		-Itests/seams -I. -I$(UPSTREAM)/src -I$(UPSTREAM)/examples/nrfmast -I$(UPSTREAM)/examples/kiss_modem \
		-I$(LPP) -I$(CRYPTO) \
		tests/lua_radio.cpp tests/packet_hooks.cpp SharedRadio.cpp PinePeerLink.cpp $(UPSTREAM)/src/Dispatcher.cpp $(UPSTREAM)/src/helpers/StaticPoolPacketManager.cpp $(UPSTREAM)/src/Packet.cpp \
		$(NATIVE)/crypto/SHA256.o $(NATIVE)/crypto/Hash.o $(NATIVE)/crypto/Crypto.o \
		-Wl,--gc-sections -o "$(NATIVE)/lua-radio"
	ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=halt_on_error=1 "$(NATIVE)/lua-radio"
.PHONY: packet-lua-test
packet-lua-test: $(LUA_TEST_OBJECTS)
	TMPDIR="$(NATIVE)" $(CXX) -std=c++17 $(LUA_TEST_FLAGS) -DONCHIP_BOT_VM_TEST=1 \
		-I../esp32/tests tests/packet_lua.cpp ../runtime/PacketLua.cpp $(LUA_NATIVE)/hlua_core.cpp \
		$(LUA_TEST_OBJECTS) -Wl,--gc-sections -lm -pthread -o "$(NATIVE)/packet-lua"
	"$(NATIVE)/packet-lua"
# Native 64-bit Lua objects exhaust Pine's heap before the parser reaches
# the nesting limit. Exercise publication with the same ABI as lua-storage.
production-lua-source-parser-test:
	$(MAKE) -C ../esp32 lifecycle-test BOT_INTEGRATION=1 ADMIN_INTEGRATION=1 ONCHIP_BOT_WASM=0 \
		CC="$(CC) $(LUA_HOST_ABI)" CXX="$(CXX) $(LUA_HOST_ABI)" \
		UPSTREAM="$(SOURCE)" BOT_LUA_NATIVE="$(LUA_NATIVE)" BOT_LUA_C_STACK_LIMIT=32 \
		TEST_FLAGS='-DONCHIP_BOT_COMPACT_PROFILE=1 -DONCHIP_BOT_JOB_LIMIT=2 -DPINE_PARSER_STACK_TEST=1 -DMESHCORE_MAST_ADMIN=1 -DMESHCORE_MAST_WEB_TEST=1'
$(NATIVE)/lua-lfs.o: $(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs.c
	@mkdir -p "$(@D)"
	TMPDIR="$(NATIVE)" $(CC) -m32 -malign-double -O1 -g -c "$<" -o "$@"
$(NATIVE)/lua-lfs-util.o: $(FRAMEWORK)/libraries/Adafruit_LittleFS/src/littlefs/lfs_util.c
	@mkdir -p "$(@D)"
	TMPDIR="$(NATIVE)" $(CC) -m32 -malign-double -O1 -g -c "$<" -o "$@"
production-lua-test: production-lua-radio-test $(NATIVE)/lua-lfs.o $(NATIVE)/lua-lfs-util.o \
	$(NATIVE)/crypto/SHA256.o $(NATIVE)/crypto/Hash.o $(NATIVE)/crypto/Crypto.o

.PHONY: adaptive-arm-check
adaptive-arm-check:
	@mkdir -p "$(NATIVE)"
	$(HOME)/.platformio/packages/toolchain-gccarmnoneeabi/bin/arm-none-eabi-g++ \
		-std=c++11 -Os -Wall -Wextra -Werror -mcpu=cortex-m4 -mthumb \
		-I../esp32 -I../runtime -c ../esp32/tests/adaptive_admission.cpp -o "$(NATIVE)/adaptive-admission.o"

.PHONY: companion-backup bootloader uf2-backup upload-rx upload-rf hardware-check status fleet-profile fleet-name runtime-check
companion-backup bootloader hardware-check status fleet-profile fleet-name runtime-check:
	@test -n "$(PORT)" || { echo "Set PORT to the explicitly reserved Seeed USB by-id path." >&2; exit 1; }
	@if test "$@" != bootloader; then test -n "$(RECORD)" || { echo "Set RECORD to a new private repository subdirectory." >&2; exit 1; }; fi
	$(PYTHON) hardware.py "$@" --port "$(PORT)" $(if $(RECORD),--directory "$(RECORD)") \
		$(if $(and $(filter hardware-check status,$@),$(filter nrfmast nrfmast_fleet nrfmast_fleet_lua,$(ENV))),--rf-enabled)

uf2-backup:
	@test -n "$(UF2_MOUNT)" -a -n "$(RECORD)" || { echo "Set UF2_MOUNT and a private repository RECORD directory." >&2; exit 1; }
	$(PYTHON) hardware.py uf2-backup --mount "$(UF2_MOUNT)" --directory "$(RECORD)"

upload-rx upload-rf:
	@test -n "$(PORT)" || { echo "Set PORT to the explicitly reserved Seeed USB port." >&2; exit 1; }
	$(PYTHON) hardware.py require-bootloader --port "$(PORT)"
	$(MAKE) build ENV=$(UPLOAD_ENV)
	$(PYTHON) "$(NRFUTIL)" dfu serial --package "$(UPSTREAM)/.pio/build/$(UPLOAD_ENV)/firmware.zip" \
		--port "$(PORT)" --baudrate 115200 --singlebank
