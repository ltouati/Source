/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include "uart16550.h"

#include <string.h>

#define UART_REG_RBR_THR	0
#define UART_REG_IER		1
#define UART_REG_IIR_FCR	2
#define UART_REG_LCR		3
#define UART_REG_MCR		4
#define UART_REG_LSR		5
#define UART_REG_MSR		6
#define UART_REG_SCR		7

#define UART_IER_RDI		(1U << 0)
#define UART_IER_THRI		(1U << 1)

#define UART_IIR_NO_INT		0x01U
#define UART_IIR_THRI		0x02U
#define UART_IIR_RDI		0x04U
#define UART_IIR_FIFO_EN	0xC0U

#define UART_LCR_DLAB		0x80U

#define UART_LSR_DR		0x01U
#define UART_LSR_THRE		0x20U
#define UART_LSR_TEMT		0x40U

#define UART_MSR_DCD		0x80U
#define UART_MSR_DSR		0x20U
#define UART_MSR_CTS		0x10U


static bool
uart_rx_has_data(const struct uart16550 *u)
{
	return u->rx_head != u->rx_tail;
}


static void
uart_update_irq(struct uart16550 *u)
{
	bool want = false;
	if ((u->ier & UART_IER_RDI) != 0 && uart_rx_has_data(u))
		want = true;
	if ((u->ier & UART_IER_THRI) != 0 && u->thr_empty_irq)
		want = true;

	if (want != u->irq_asserted) {
		u->irq_asserted = want;
		if (u->irq_cb != NULL)
			u->irq_cb(u->opaque, UART_COM1_IRQ, want);
	}
}


void
uart16550_init(struct uart16550 *u, uart_tx_cb_t tx_cb,
	uart_irq_cb_t irq_cb, void *opaque)
{
	memset(u, 0, sizeof(*u));
	u->lcr = 0x03;	/* 8N1 */
	u->dll = 0x01;	/* 115200 baud divisor */
	u->thr_empty_irq = true;
	u->tx_cb = tx_cb;
	u->irq_cb = irq_cb;
	u->opaque = opaque;
}


void
uart16550_push_rx(struct uart16550 *u, const uint8_t *data, size_t len)
{
	size_t i;
	for (i = 0; i < len; i++) {
		uint32_t next = (u->rx_head + 1U) % UART_RX_FIFO_SIZE;
		if (next == u->rx_tail)
			break;
		u->rx_buf[u->rx_head] = data[i];
		u->rx_head = next;
	}
	uart_update_irq(u);
}


uint8_t
uart16550_read(struct uart16550 *u, uint16_t offset)
{
	switch (offset & 7U) {
		case UART_REG_RBR_THR:
			if ((u->lcr & UART_LCR_DLAB) != 0)
				return u->dll;
			if (uart_rx_has_data(u)) {
				uint8_t ch = u->rx_buf[u->rx_tail];
				u->rx_tail = (u->rx_tail + 1U) % UART_RX_FIFO_SIZE;
				uart_update_irq(u);
				return ch;
			}
			return 0;

		case UART_REG_IER:
			if ((u->lcr & UART_LCR_DLAB) != 0)
				return u->dlm;
			return u->ier;

		case UART_REG_IIR_FCR: {
			uint8_t iir = (u->fcr & 1U) != 0 ? UART_IIR_FIFO_EN : 0;
			if ((u->ier & UART_IER_RDI) != 0 && uart_rx_has_data(u)) {
				iir |= UART_IIR_RDI;
			} else if ((u->ier & UART_IER_THRI) != 0 && u->thr_empty_irq) {
				iir |= UART_IIR_THRI;
				u->thr_empty_irq = false;
				uart_update_irq(u);
			} else {
				iir |= UART_IIR_NO_INT;
			}
			return iir;
		}

		case UART_REG_LCR:
			return u->lcr;

		case UART_REG_MCR:
			return u->mcr;

		case UART_REG_LSR: {
			uint8_t lsr = UART_LSR_THRE | UART_LSR_TEMT;
			if (uart_rx_has_data(u))
				lsr |= UART_LSR_DR;
			return lsr;
		}

		case UART_REG_MSR:
			return UART_MSR_DCD | UART_MSR_DSR | UART_MSR_CTS;

		case UART_REG_SCR:
			return u->scr;

		default:
			return 0;
	}
}


void
uart16550_write(struct uart16550 *u, uint16_t offset, uint8_t val)
{
	switch (offset & 7U) {
		case UART_REG_RBR_THR:
			if ((u->lcr & UART_LCR_DLAB) != 0) {
				u->dll = val;
			} else {
				if (u->tx_cb != NULL)
					u->tx_cb(u->opaque, val);
				u->thr_empty_irq = true;
				uart_update_irq(u);
			}
			break;

		case UART_REG_IER:
			if ((u->lcr & UART_LCR_DLAB) != 0) {
				u->dlm = val;
			} else {
				uint8_t prev = u->ier;
				u->ier = val & 0x0FU;
				if ((u->ier & UART_IER_THRI) != 0 &&
				    (prev & UART_IER_THRI) == 0)
					u->thr_empty_irq = true;
				uart_update_irq(u);
			}
			break;

		case UART_REG_IIR_FCR:
			u->fcr = val;
			if ((val & 0x02U) != 0) {
				u->rx_head = 0;
				u->rx_tail = 0;
				uart_update_irq(u);
			}
			break;

		case UART_REG_LCR:
			u->lcr = val;
			break;

		case UART_REG_MCR:
			u->mcr = val;
			break;

		case UART_REG_SCR:
			u->scr = val;
			break;

		default:
			break;
	}
}
