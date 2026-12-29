CC = gcc
PKG_CONFIG ?= pkg-config
PACKAGES = epoxy gl x11
CFLAGS += -O2 -Wall -Wextra
CPPFLAGS += $(shell $(PKG_CONFIG) --cflags $(PACKAGES))
LDLIBS += $(shell $(PKG_CONFIG) --libs $(PACKAGES)) -lm

.PHONY: all clean
all: gl46_stage3a_test gl46_stage3b_test gl46_stage3d_test

gl46_stage3a_test: gl46_stage3a_test.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

gl46_stage3b_test: gl46_stage3b_test.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

gl46_stage3d_test: gl46_stage3d_test.c Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	$(RM) gl46_stage3a_test gl46_stage3b_test gl46_stage3d_test
