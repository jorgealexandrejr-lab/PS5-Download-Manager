# PS5 Download Manager
#   make test   host tests (clang)
#   make        the PS5 payload (needs PS5_PAYLOAD_SDK)

BUILD := build/host
GEN := $(BUILD)/gen
CC_HOST := clang
HFLAGS := -std=c11 -Wall -Wextra -Werror -Wframe-larger-than=8192 -O1 -g -Isrc -I$(GEN) -D_DEFAULT_SOURCE

CORE := src/util.c src/log.c src/json.c src/ui_text.c src/hash.c src/settings.c src/http.c src/resolver.c src/fs.c src/dl.c
HLIBS := -lpthread -larchive

.PHONY: all ps5 test clean

all: ps5

ps5:
ifndef PS5_PAYLOAD_SDK
	$(error PS5_PAYLOAD_SDK is undefined: export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk)
endif
	$(MAKE) -f ps5.mk

test:
	@mkdir -p $(GEN)
	python3 tools/embed_web.py web/index.html $(GEN)/web_index.h HTML_INDEX
	$(CC_HOST) $(HFLAGS) src/json.c src/http.c src/log.c tests/test_parse.c -lpthread -o $(BUILD)/test_parse
	./$(BUILD)/test_parse
	$(CC_HOST) $(HFLAGS) src/util.c src/log.c src/json.c src/ui_text.c src/hash.c src/fs.c tests/test_fs.c $(HLIBS) -o $(BUILD)/test_fs
	./$(BUILD)/test_fs > $(BUILD)/test_fs.out || (cat $(BUILD)/test_fs.out; false)
	grep checks $(BUILD)/test_fs.out
	$(CC_HOST) $(HFLAGS) $(CORE) tests/test_dl_local.c $(HLIBS) -o $(BUILD)/test_dl_local
	./$(BUILD)/test_dl_local > $(BUILD)/test_dl_local.out || (grep -E "FAIL|checks" $(BUILD)/test_dl_local.out; false)
	grep checks $(BUILD)/test_dl_local.out
	$(CC_HOST) $(HFLAGS) $(CORE) tests/test_features.c $(HLIBS) -o $(BUILD)/test_features
	./$(BUILD)/test_features > $(BUILD)/test_features.out || (cat $(BUILD)/test_features.out; false)
	grep checks $(BUILD)/test_features.out
	$(CC_HOST) $(HFLAGS) $(CORE) src/web.c src/launcher.c src/main.c $(HLIBS) -o $(BUILD)/ps5dm_host
	python3 tools/check_i18n.py

clean:
	rm -rf build
