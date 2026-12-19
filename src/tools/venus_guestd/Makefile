# SPDX-License-Identifier: MIT
# Copyright (c) 2026 RenkuOS Contributors

CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -std=c11 -I../../../headers/private
LDFLAGS ?= -ldl -lpthread -lm

all: venus_guestd

VENUS_HEADERS = $(wildcard ../../../headers/private/graphics/venus/*.h)
AUDIO_ROUTE_TEST = ../../tests/libs/venus/venus_audio_route_test.c

venus_guestd: venus_guestd.c $(wildcard venus_*.h) $(VENUS_HEADERS)
	$(CC) $(CFLAGS) -o $@ venus_guestd.c $(LDFLAGS)

venus_audio_route_test: $(AUDIO_ROUTE_TEST) venus_guestd_audio.h $(VENUS_HEADERS)
	$(CC) $(CFLAGS) -D_GNU_SOURCE -Wno-unused-function -o $@ $< $(LDFLAGS)

check: venus_audio_route_test
	./venus_audio_route_test

clean:
	rm -f venus_guestd venus_audio_route_test

.PHONY: all check clean
