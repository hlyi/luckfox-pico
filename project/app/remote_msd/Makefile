ifeq ($(APP_PARAM), )
    APP_PARAM:=../Makefile.param
    include $(APP_PARAM)
endif

export LC_ALL=C
SHELL:=/bin/bash

CURRENT_DIR := $(shell pwd)

PKG_NAME := remote_msd
PKG_BIN ?= out

OPENSSL_DIR := ../../../sysdrv/tools/board/toolkits/openssl
OPENSSL_OUT := $(OPENSSL_DIR)/out
ZLIB_OUT := ../../../sysdrv/tools/board/toolkits/zlib/out

RK_APP_CFLAGS := -Os -Wall -Wextra -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
	-I$(OPENSSL_OUT)/include -I$(ZLIB_OUT)/include
# Link static so msd_http does not depend on the rootfs libc version.
RK_APP_LDFLAGS := -static -pthread -Wl,-z,noexecstack \
	-L$(OPENSSL_OUT)/lib -L$(ZLIB_OUT)/lib

PKG_TARGET := remote_msd-build

all: $(PKG_TARGET)
	@echo "build $(PKG_NAME) done"

remote_msd-build: openssl-dep
	rm -rf $(PKG_BIN); \
	mkdir -p $(PKG_BIN)/bin; \
	$(RK_APP_CROSS)-gcc msd_http.c config_store.c msd_config.c -o $(PKG_BIN)/bin/msd_http \
		$(RK_APP_CFLAGS) $(RK_APP_LDFLAGS) $(RK_APP_OPTS) \
		-lssl -lcrypto -lz -latomic
	$(call MAROC_COPY_PKG_TO_APP_OUTPUT, $(RK_APP_OUTPUT), $(PKG_BIN))

openssl-dep:
	@test -f $(OPENSSL_OUT)/lib/libssl.a || $(MAKE) -C $(OPENSSL_DIR)

clean:
	@rm -rf $(PKG_BIN)

distclean: clean

info:
	@echo -e "$(C_YELLOW)----------------------------------------------------------------------$(C_NORMAL)"
	@echo -e "PKG_NAME=$(PKG_NAME)"
	@echo -e "Builds msd_http: HTTP/HTTPS/file URL backed USB CD-ROM (NBD + configfs gadget)"
	@echo -e "$(C_YELLOW)----------------------------------------------------------------------$(C_NORMAL)"
