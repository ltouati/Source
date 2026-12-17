/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#ifndef _GPU_MICROVM_UART16550_H_
#define _GPU_MICROVM_UART16550_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UART_COM1_BASE		0x3F8U
#define UART_COM1_END		0x3FFU
#define UART_COM1_IRQ		4

#define UART_RX_FIFO_SIZE	256U

typedef void (*uart_tx_cb_t)(void *opaque, uint8_t ch);
typedef void (*uart_irq_cb_t)(void *opaque, int irq, bool level);

struct uart16550 {
	uint8_t ier;
	uint8_t fcr;
	uint8_t lcr;
	uint8_t mcr;
	uint8_t scr;
	uint8_t dll;
	uint8_t dlm;
	bool thr_empty_irq;
	bool irq_asserted;

	uint8_t rx_buf[UART_RX_FIFO_SIZE];
	uint32_t rx_head;
	uint32_t rx_tail;

	uart_tx_cb_t tx_cb;
	uart_irq_cb_t irq_cb;
	void *opaque;
};

void uart16550_init(struct uart16550 *u, uart_tx_cb_t tx_cb,
	uart_irq_cb_t irq_cb, void *opaque);

void uart16550_push_rx(struct uart16550 *u, const uint8_t *data, size_t len);

uint8_t uart16550_read(struct uart16550 *u, uint16_t offset);
void uart16550_write(struct uart16550 *u, uint16_t offset, uint8_t val);

#ifdef __cplusplus
}
#endif

#endif /* _GPU_MICROVM_UART16550_H_ */
