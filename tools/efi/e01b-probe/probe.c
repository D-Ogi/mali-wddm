/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * E01b Bare-Metal Read-Only AArch64 Hardware Probe for DOOGEE U10 (RK3562).
 *
 * Zero writes to OTP, PMIC, eMMC, or GPU MMIO.
 * Reads CPU exception level (CurrentEL), MIDR_EL1, ID_AA64MMFR0_EL1, CNTFRQ_EL0, SCTLR,
 * live PSCI version via SMC, and the U-Boot-patched FDT (/reserved-memory/drm-logo@0 and /memory).
 *
 * Renders the full hex report directly onto the active MIPI-DSI framebuffer (and UART0),
 * counts down 20 seconds so the screen can be read/photographed, and cleanly reboots via
 * PSCI SYSTEM_RESET (0x84000009) back into Android slot _a.
 */

#include <stdint.h>
#include "fdt_min.h"
#include "font8x8.h"

#define RK3562_UART0_BASE    0xFF210000ULL
#define QEMU_PL011_BASE      0x09000000ULL

#define PSCI_FN_VERSION      0x84000000ULL
#define PSCI_FN_SYSTEM_OFF   0x84000008ULL
#define PSCI_FN_SYSTEM_RESET 0x84000009ULL

#define PANEL_W              800u
#define PANEL_H              1280u
#define FONT_SCALE           3u /* 15x21 px glyphs -> 18x30 cell, fits 42 chars cleanly on 800x1280 */

static uint64_t g_fb_base  = 0;
static uint64_t g_fb_size  = 0;
static uint32_t g_fb_bpp   = 4;
static uint32_t g_cursor_y = 40;

static void uart_putc(char c)
{
#ifdef E01B_QEMU_VIRT
    volatile uint32_t * dr = (volatile uint32_t *)(uintptr_t)(QEMU_PL011_BASE + 0x00u);
    volatile uint32_t * fr = (volatile uint32_t *)(uintptr_t)(QEMU_PL011_BASE + 0x18u);
    if (c == '\n') {
        while ((*fr & (1u << 5)) != 0u) {}
        *dr = '\r';
    }
    while ((*fr & (1u << 5)) != 0u) {}
    *dr = (uint32_t)(uint8_t)c;
#else
    /* DW-APB-UART0 on RK3562 (MMIO32, reg-shift 2: THR=0x00, LSR=0x14 bit 5 THRE). */
    volatile uint32_t * thr = (volatile uint32_t *)(uintptr_t)(RK3562_UART0_BASE + 0x00u);
    volatile uint32_t * lsr = (volatile uint32_t *)(uintptr_t)(RK3562_UART0_BASE + 0x14u);
    uint32_t guard;
    if (c == '\n') {
        for (guard = 0; guard < 100000u && ((*lsr & 0x20u) == 0u); guard++) {}
        *thr = '\r';
    }
    for (guard = 0; guard < 100000u && ((*lsr & 0x20u) == 0u); guard++) {}
    *thr = (uint32_t)(uint8_t)c;
#endif
}

static void uart_puts(const char * s)
{
    while (*s) {
        uart_putc(*s++);
    }
}

static void dcache_clean_range(uint64_t addr, uint64_t size)
{
    uint64_t p = addr & ~63ULL;
    uint64_t end = addr + size;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64ULL;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void fb_put_pixel(uint32_t x, uint32_t y, uint32_t rgb)
{
    if (g_fb_base == 0u || x >= PANEL_W || y >= PANEL_H) {
        return;
    }
    if (g_fb_bpp == 4u) {
        uint64_t off = ((uint64_t)y * PANEL_W + x) * 4u;
        if (off + 4u <= g_fb_size) {
            *(volatile uint32_t *)(uintptr_t)(g_fb_base + off) = rgb;
        }
    } else if (g_fb_bpp == 2u) {
        uint64_t off = ((uint64_t)y * PANEL_W + x) * 2u;
        if (off + 2u <= g_fb_size) {
            uint16_t r5 = (uint16_t)(((rgb >> 16) & 0xFFu) >> 3);
            uint16_t g6 = (uint16_t)(((rgb >> 8)  & 0xFFu) >> 2);
            uint16_t b5 = (uint16_t)((rgb & 0xFFu) >> 3);
            *(volatile uint16_t *)(uintptr_t)(g_fb_base + off) = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
    }
}

static void fb_clear(uint32_t bg_rgb)
{
    uint32_t x, y;
    if (g_fb_base == 0u) return;
    for (y = 0; y < PANEL_H; y++) {
        for (x = 0; x < PANEL_W; x++) {
            fb_put_pixel(x, y, bg_rgb);
        }
    }
    dcache_clean_range(g_fb_base, (uint64_t)PANEL_W * PANEL_H * g_fb_bpp);
}

static void fb_draw_char(uint32_t x0, uint32_t y0, char c, uint32_t fg, uint32_t bg)
{
    const uint8_t * rows = magi_glyph_5x7(c);
    uint32_t r, col, sy, sx;

    for (r = 0; r < 7u; r++) {
        uint8_t bits = rows[r];
        for (col = 0; col < 5u; col++) {
            uint32_t pix = ((bits >> (4u - col)) & 1u) ? fg : bg;
            for (sy = 0; sy < FONT_SCALE; sy++) {
                for (sx = 0; sx < FONT_SCALE; sx++) {
                    fb_put_pixel(x0 + col * FONT_SCALE + sx, y0 + r * FONT_SCALE + sy, pix);
                }
            }
        }
    }
}

static void fb_draw_line_at(uint32_t y0, const char * s, uint32_t fg, uint32_t bg)
{
    uint32_t x = 24u;
    if (g_fb_base == 0u) return;
    while (*s && x + 6u * FONT_SCALE < PANEL_W) {
        fb_draw_char(x, y0, *s++, fg, bg);
        x += 6u * FONT_SCALE;
    }
    dcache_clean_range(
        g_fb_base + (uint64_t)y0 * PANEL_W * g_fb_bpp,
        (uint64_t)(8u * FONT_SCALE) * PANEL_W * g_fb_bpp);
}

static void emit_line(const char * s, uint32_t fg)
{
    uart_puts(s);
    uart_puts("\n");
    fb_draw_line_at(g_cursor_y, s, fg, 0xFF0A192Fu);
    g_cursor_y += 10u * FONT_SCALE;
}

static char * append_str(char * dst, const char * s)
{
    while (*s) *dst++ = *s++;
    *dst = '\0';
    return dst;
}

static char * append_hex(char * dst, uint64_t val, uint32_t digits)
{
    static const char hex[] = "0123456789ABCDEF";
    uint32_t i;
    *dst++ = '0';
    *dst++ = 'X';
    for (i = 0; i < digits; i++) {
        *dst++ = hex[(val >> ((digits - 1u - i) * 4u)) & 0xFu];
    }
    *dst = '\0';
    return dst;
}

static char * append_dec(char * dst, uint64_t val)
{
    char tmp[24];
    uint32_t n = 0;
    uint32_t i;
    if (val == 0u) {
        *dst++ = '0';
        *dst = '\0';
        return dst;
    }
    while (val > 0u && n < 22u) {
        tmp[n++] = (char)('0' + (val % 10u));
        val /= 10u;
    }
    for (i = 0; i < n; i++) {
        *dst++ = tmp[n - 1u - i];
    }
    *dst = '\0';
    return dst;
}

static uint64_t smc_call(uint64_t fn, uint64_t a1, uint64_t a2, uint64_t a3)
{
    register uint64_t r0 __asm__("x0") = fn;
    register uint64_t r1 __asm__("x1") = a1;
    register uint64_t r2 __asm__("x2") = a2;
    register uint64_t r3 __asm__("x3") = a3;
#ifdef E01B_QEMU_VIRT
    __asm__ volatile("hvc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
#else
    __asm__ volatile("smc #0" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory");
#endif
    return r0;
}

#ifndef E01B_QEMU_VIRT
static void delay_approx_1s(void)
{
    /* Pure CPU loop (zero timer trap risk at EL1/EL2); ~1s on 1.5-2.0 GHz Cortex-A53. */
    volatile uint64_t i;
    for (i = 0; i < 60000000ULL; i++) {
        __asm__ volatile("nop");
    }
}
#endif

void e01b_main(uint64_t fdt_phys)
{
    uint64_t cel = 0;
    uint64_t midr = 0;
    uint64_t mmfr0 = 0;
    uint64_t cntfrq = 0;
    uint64_t sctlr = 0;
    uint64_t psci_ver = 0;
    uint32_t el;
    e01b_fdt_info_t fdt;
    char line[64];
    char * p;
#ifndef E01B_QEMU_VIRT
    uint32_t sec;
#endif

    __asm__ volatile("mrs %0, CurrentEL" : "=r"(cel));
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));

    el = (uint32_t)((cel >> 2) & 3u);
    if (el == 2u) {
        __asm__ volatile("mrs %0, sctlr_el2" : "=r"(sctlr));
    } else {
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    }

    psci_ver = smc_call(PSCI_FN_VERSION, 0, 0, 0);
    e01b_scan_fdt(fdt_phys, &fdt);

    if (fdt.valid && fdt.drm_logo_base != 0u && fdt.drm_logo_size >= (uint64_t)PANEL_W * PANEL_H * 2u) {
        g_fb_base = fdt.drm_logo_base;
        g_fb_size = fdt.drm_logo_size;
        g_fb_bpp  = (fdt.drm_logo_size >= (uint64_t)PANEL_W * PANEL_H * 4u) ? 4u : 2u;
        fb_clear(0xFF0A192Fu);
    }

    emit_line("MAGI E01B LIVE RK3562 PROBE", 0xFFFFD700u);
    emit_line("READ-ONLY RAM BOOT (NO EMMC)", 0xFF00E5FFu);

    p = append_str(line, "CURRENTEL = EL");
    p = append_dec(p, el);
    p = append_str(p, " (");
    p = append_hex(p, cel, 2u);
    append_str(p, ")");
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "MIDR_EL1  = ");
    append_hex(p, midr, 8u);
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "MMFR0_EL1 = ");
    append_hex(p, mmfr0, 16u);
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "SCTLR_ELX = ");
    append_hex(p, sctlr, 8u);
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "CNTFRQ    = ");
    p = append_dec(p, cntfrq);
    append_str(p, " HZ");
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "PSCI_VER  = ");
    append_hex(p, psci_ver, 8u);
    emit_line(line, 0xFF7CFC00u);

    p = append_str(line, "FDT_PHYS  = ");
    append_hex(p, fdt_phys, 16u);
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "FDT_VALID = ");
    p = append_dec(p, fdt.valid);
    p = append_str(p, " SZ=");
    append_hex(p, fdt.total_size, 6u);
    emit_line(line, 0xFFFFFFFFu);

    p = append_str(line, "LOGO_BASE = ");
    append_hex(p, fdt.drm_logo_base, 16u);
    emit_line(line, 0xFFFFD700u);

    p = append_str(line, "LOGO_SIZE = ");
    append_hex(p, fdt.drm_logo_size, 16u);
    emit_line(line, 0xFFFFD700u);

    p = append_str(line, "MEM0_BASE = ");
    append_hex(p, fdt.mem0_base, 16u);
    emit_line(line, 0xFF00E5FFu);

    p = append_str(line, "MEM0_SIZE = ");
    append_hex(p, fdt.mem0_size, 16u);
    emit_line(line, 0xFF00E5FFu);

    p = append_str(line, "MEM1_BASE = ");
    append_hex(p, fdt.mem1_base, 16u);
    emit_line(line, 0xFF00E5FFu);

    p = append_str(line, "MEM1_SIZE = ");
    append_hex(p, fdt.mem1_size, 16u);
    emit_line(line, 0xFF00E5FFu);

    uart_puts("MAGI_E01B_PROBE_PASS\n");

#ifdef E01B_QEMU_VIRT
    /* Exit QEMU cleanly immediately after verification. */
    smc_call(PSCI_FN_SYSTEM_OFF, 0, 0, 0);
#else
    /* Hold screen for ~45 seconds with live countdown, then clean PSCI reboot. */
    for (sec = 45u; sec > 0u; sec--) {
        p = append_str(line, "REBOOT IN ");
        p = append_dec(p, sec);
        append_str(p, " S (SNAP PHOTO!)   ");
        fb_draw_line_at(g_cursor_y, line, 0xFFFF8800u, 0xFF0A192Fu);
        delay_approx_1s();
    }
    fb_draw_line_at(g_cursor_y, "REBOOTING VIA PSCI...           ", 0xFF7CFC00u, 0xFF0A192Fu);
    smc_call(PSCI_FN_SYSTEM_RESET, 0, 0, 0);
#endif
}
