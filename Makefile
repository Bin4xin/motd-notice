# Makefile —— 分级 SSH 登录横幅系统
#
# 目标：
#   make            编译 build/motdctl
#   make check      编译并跑冒烟清单 tests/smoke.sh（只读，不写系统文件）
#   make e2e        编译并跑写入路径自检 tests/e2e-root.sh（需要 root: sudo make e2e）
#   make install    安装二进制到 $(DESTDIR)/usr/local/bin
#   make clean      清理构建产物

CC       ?= cc
CFLAGS   ?= -O2 -Wall -Wextra -std=c11
LDFLAGS  ?=

PREFIX   ?= /usr/local
BINDIR   ?= $(PREFIX)/bin
DESTDIR  ?=

SRCDIR   := src
BUILDDIR := build
BIN      := $(BUILDDIR)/motdctl
SRC      := $(SRCDIR)/motdctl.c $(SRCDIR)/motdhelp.c

.PHONY: all check e2e install clean

all: $(BIN)

$(BIN): $(SRC)
	@mkdir -p $(BUILDDIR)
	$(CC) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS)

check: $(BIN)
	sh tests/smoke.sh $(BIN)

e2e: $(BIN)
	sh tests/e2e-root.sh $(BIN)

install: $(BIN)
	install -d -m 0755 $(DESTDIR)$(BINDIR)
	install -m 0755 $(BIN) $(DESTDIR)$(BINDIR)/motdctl

clean:
	rm -rf $(BUILDDIR)
