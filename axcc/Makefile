# ============================================================
# AXIS Compiler (axcc) – Makefile
# ============================================================
# Bootstrap with:  make          (uses cc / gcc / mingw)
# Clean with:      make clean
# ============================================================

CC       ?= gcc
CFLAGS   := -std=c11 -Wall -Wextra -Wpedantic -O2 -Iinclude
LDFLAGS  :=
ifeq ($(OS),Windows_NT)
    EXE := axis.exe
    # 16 MB of stack for long expressions, see MAX_DEPTH in parser.c
    LDFLAGS += -Wl,--stack,16777216
    WINDRES ?= windres
    RESOURCE := build/resource.o
else
    EXE := axis
endif

SRCDIR   := src
INCDIR   := include
OBJDIR   := build

SRCS := $(wildcard $(SRCDIR)/*.c)
OBJS := $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(SRCS))
DEPS := $(OBJS:.o=.d)

.PHONY: all clean

all: $(EXE)

$(EXE): $(OBJS) $(RESOURCE)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)
ifeq ($(OS),Windows_NT)
	@echo @"%%~dp0axis.exe" %%* > $(subst axis.exe,ax.bat,$@)
else
	@ln -sf axis $(subst axis,ax,$@)
endif

$(OBJDIR)/%.o: $(SRCDIR)/%.c | $(OBJDIR)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OBJDIR)/resource.o: $(SRCDIR)/axis.rc $(SRCDIR)/axis.manifest | $(OBJDIR)
	$(WINDRES) -I $(SRCDIR) $< $@

# Rebuild an object file when a header it includes has changed
-include $(DEPS)

$(OBJDIR):
ifeq ($(OS),Windows_NT)
	@if not exist $(OBJDIR) mkdir $(OBJDIR)
else
	@mkdir -p $(OBJDIR)
endif

clean:
	rm -rf $(OBJDIR) $(EXE)
