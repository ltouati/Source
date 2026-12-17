# SPDX-License-Identifier: MIT
# Copyright (c) 2026 RenkuOS Contributors

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -I../../../headers/private
LDFLAGS ?= -ldl -lpthread -lm

all: venus_guestd

venus_guestd: venus_guestd.c ../../../headers/private/graphics/venus/venus_protocol.h ../../../headers/private/graphics/venus/venus_ring.h
	$(CC) $(CFLAGS) -o $@ venus_guestd.c $(LDFLAGS)

clean:
	rm -f venus_guestd

.PHONY: all clean
