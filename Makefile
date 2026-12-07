# tinycode - plain Makefile (works with GNU make 3.80+ / Xcode 2.5 on Mac OS X 10.4)
#
#   make                  build with vendored BearSSL (default)
#   make TLS=openssl      build against OpenSSL (OPENSSL_PREFIX=/path if needed)
#   make TLS=none         plain HTTP only (e.g. Ollama in the LAN)
#   make test             unit + end-to-end tests (offline)
#   make test-live        live tests against Ollama / api.anthropic.com
#   make install PREFIX=/usr/local

CC      ?= cc
TLS     ?= bearssl
PREFIX  ?= /usr/local
OPT     ?= -O2
CFLAGS  ?= $(OPT)
WARN    = -Wall -Wextra -Wno-unused-parameter
STD     = -std=gnu99
BUILD   = build
BIN     ?= tinycode

SRC = src/main.c src/agent.c src/planq.c src/commands.c src/llm.c src/http.c src/net.c \
      src/sse.c src/skills.c src/images.c src/inflate.c src/pdf.c src/taskplan.c src/repomap.c src/json.c src/buf.c src/compat.c src/config.c src/perm.c src/ui.c src/update.c src/setup.c src/github.c \
      src/tls_common.c src/tools/tools.c src/tools/tool_fs.c \
      src/tools/tool_search.c src/tools/tool_bash.c src/tools/tool_web.c
LIBSRC = $(filter-out src/main.c src/setup.c src/github.c,$(SRC))

INC = -Isrc -I$(BUILD) -Ivendor/linenoise
TLSLIBS =
TLSDEP =

ifeq ($(TLS),bearssl)
  SRC += src/tls_bearssl.c
  INC += -Ivendor/bearssl/inc
  TLSDEP = $(BUILD)/libbearssl.a
  TLSLIBS = $(BUILD)/libbearssl.a
endif
ifeq ($(TLS),openssl)
  SRC += src/tls_openssl.c
  ifneq ($(OPENSSL_PREFIX),)
    INC += -I$(OPENSSL_PREFIX)/include
    TLSLIBS = -L$(OPENSSL_PREFIX)/lib
  endif
  TLSLIBS += -lssl -lcrypto
endif
ifeq ($(TLS),none)
  SRC += src/tls_none.c
endif

OBJ    = $(patsubst %.c,$(BUILD)/$(TLS)/%.o,$(SRC)) $(BUILD)/$(TLS)/linenoise.o
LIBOBJ = $(patsubst %.c,$(BUILD)/$(TLS)/%.o,$(LIBSRC))

BEARSSL_SRC = $(wildcard vendor/bearssl/src/*.c vendor/bearssl/src/*/*.c)
BEARSSL_OBJ = $(patsubst vendor/bearssl/src/%.c,$(BUILD)/brssl/%.o,$(BEARSSL_SRC))

# commit the binary is built from (update check); the installer passes it for tarballs
GIT_COMMIT ?= $(shell test -e .git && git rev-parse HEAD 2>/dev/null)

all: $(BIN)

$(BUILD)/commit.h: FORCE
	@mkdir -p $(BUILD)
	@echo '#define TC_COMMIT "$(GIT_COMMIT)"' > $@.tmp; \
	 if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv $@.tmp $@; fi

$(BUILD)/$(TLS)/src/update.o: $(BUILD)/commit.h

FORCE:

$(BIN): $(OBJ) $(TLSDEP)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $(OBJ) $(TLSLIBS)

$(BUILD)/$(TLS)/%.o: %.c src/*.h src/tools/*.h
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(INC) -c -o $@ $<

$(BUILD)/$(TLS)/linenoise.o: vendor/linenoise/linenoise.c vendor/linenoise/linenoise.h
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(CFLAGS) -Ivendor/linenoise -c -o $@ $<

$(BUILD)/brssl/%.o: vendor/bearssl/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -Ivendor/bearssl/inc -Ivendor/bearssl/src -c -o $@ $<

$(BUILD)/libbearssl.a: $(BEARSSL_OBJ)
	rm -f $@
	ar rcs $@ $(BEARSSL_OBJ)

# ---------------- tests ----------------

TEST_BIN = $(BUILD)/$(TLS)/unit_tests $(BUILD)/mock_server

$(BUILD)/$(TLS)/unit_tests: tests/unit_tests.c $(LIBOBJ) $(TLSDEP)
	$(CC) $(STD) $(CFLAGS) $(WARN) $(INC) -o $@ tests/unit_tests.c $(LIBOBJ) $(TLSLIBS)

$(BUILD)/mock_server: tests/mock_server.c
	@mkdir -p $(BUILD)
	$(CC) $(STD) $(CFLAGS) $(WARN) -o $@ tests/mock_server.c

test: $(BIN) $(TEST_BIN)
	$(BUILD)/$(TLS)/unit_tests
	sh tests/e2e.sh ./$(BIN) $(BUILD)/mock_server

test-live: $(BIN)
	sh tests/live.sh ./$(BIN)

install: $(BIN)
	mkdir -p $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/share/tinycode
	cp $(BIN) $(DESTDIR)$(PREFIX)/bin/
	cp certs/cacert.pem $(DESTDIR)$(PREFIX)/share/tinycode/

clean:
	rm -rf $(BUILD)/bearssl $(BUILD)/openssl $(BUILD)/none $(BUILD)/mock_server $(BIN) $(BUILD)/libbearssl.a
	rm -rf $(BUILD)/brssl

distclean:
	rm -rf $(BUILD) tinycode tinycode-*

.PHONY: all test test-live install clean distclean FORCE
