/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * Clean-room Bluetooth H4 UART HCI packet framing + RK3562 DW-APB-UART1 (0xFF670000)
 * definitions for SeekWave SKW6621S Bluetooth 5.x (ACPI\RKCP662B, Windows BTHX).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Bluetooth H4 UART packet indicators (Bluetooth Core Spec Vol 4 Part A). */
#define H4_TYPE_COMMAND   0x01u
#define H4_TYPE_ACL_DATA  0x02u
#define H4_TYPE_SCO_DATA  0x03u
#define H4_TYPE_EVENT     0x04u

/* DW-APB-UART 32-bit MMIO register offsets (stride = 4 bytes, 0xFF670000). */
#define UART_RBR_THR_DLL  0x00u
#define UART_IER_DLH      0x04u
#define UART_IIR_FCR      0x08u
#define UART_LCR          0x0Cu
#define UART_MCR          0x10u
#define UART_LSR          0x14u
#define UART_MSR          0x18u
#define UART_USR          0x7Cu

#define UART_LSR_DR       (1u << 0)
#define UART_LSR_THRE     (1u << 5)
#define UART_LCR_DLAB     (1u << 7)
#define UART_LCR_8N1      0x03u
#define UART_MCR_RTS_AFCE 0x22u /* RTS | Auto Flow Control */

#define RK_GPIO0_BASE     0xFF260000ULL
#define SKW_BT_WAKE_PIN   23u /* GPIO0_C7 */
#define SKW_BT_IRQ_PIN    22u /* GPIO0_C6 */

#define MAGI_BT_MAX_PKT   1040u

typedef struct magi_h4_framer {
    uint8_t  buf[MAGI_BT_MAX_PKT];
    uint32_t len;
    uint32_t expected;
} magi_h4_framer_t;

void     magi_h4_framer_reset(magi_h4_framer_t * f);
/* Feed one UART RX byte. Returns true when a complete H4 packet is ready in f->buf[0..f->len-1]. */
bool     magi_h4_framer_push(magi_h4_framer_t * f, uint8_t byte);
/* Compute expected total H4 packet length (including indicator byte) once header bytes arrive. */
uint32_t magi_h4_expected_length(const uint8_t * buf, uint32_t len);
