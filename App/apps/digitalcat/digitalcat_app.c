/* Copyright 2026 unfedorg / Digital CAT Overlay for uv-k1-k5v3-firmware-custom
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

/*
 * Digital CAT - Kenwood TS-2000 compatible CAT rig-control overlay app
 * for FT8CN, WSJT-X, and digital modes.
 *
 * Runs modally from external SPI flash in the 4 KiB overlay RAM (API level 5).
 * Dual-watch, scanning and battery save are suspended by the modal loader.
 * On entry, AF is forced open (squelch open) so K1 speaker/line audio does not
 * clip digital mode preambles. On EXIT (or TOT / serial drop), TX is stopped
 * immediately and original radio state is restored before returning.
 *
 * Supported TS-2000 CAT commands (ASCII, ';' terminated):
 *   ID;              -> ID020;
 *   FA; / FA<11d>;   -> VFO A frequency get/set (Hz, mapped to 10 Hz units)
 *   FB; / FB<11d>;   -> VFO B frequency get/set (mapped to VFO A)
 *   FR; / FR0;       -> RX VFO get/select (VFO A only; others -> ?;)
 *   MD; / MD<n>;     -> Mode get/set: 2=USB, 4=FM, 5=AM (1=LSB -> ?;)
 *   IF;              -> Standard 38-byte status frame
 *   TX; TX0; TX1;    -> PTT ON (FM only, guarded by tx_state + USB DTR + TOT)
 *   RX;              -> PTT OFF
 *   SM0;             -> RSSI S-meter (SM00000..SM00030;)
 *   RM;              -> Dummy SWR/ALC meter (RM10000;RM30000;)
 *   <unknown>;       -> ?;
 *
 * Keys:
 *   EXIT  Stop TX (if active), restore radio state, return to main FW
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../app_api.h"

/* ---- Configurable safety constants ---- */
#define CAT_TOT_MS          25000u   /* Hardware TX timeout: 25 s */
#define CAT_CMD_MAX         32u      /* Max CAT command length */
#define CAT_UI_MS           100u     /* UI refresh period (ms) */
#define CAT_DBG_LEN         20u      /* Bottom debug text max chars */

/* ---- BK4819 register IDs ---- */
#define REG_30              0x30u    /* AF/TX/RX enable */
#define REG_38              0x38u    /* Frequency low 16 bits (10 Hz units) */
#define REG_39              0x39u    /* Frequency high 16 bits (10 Hz units) */
#define REG_47              0x47u    /* AF output enable */

/* ---- Firmware ModulationMode_t values (App/radio.h) ---- */
#define MOD_FM              0u
#define MOD_AM              1u
#define MOD_USB             2u

static struct {
    const app_api_t *A;

    /* Saved state for clean exit */
    uint32_t saved_freq;
    uint8_t  saved_mod;
    uint16_t saved_reg30;
    uint16_t saved_reg47;

    /* Active rig state */
    uint32_t freq;          /* 10 Hz units */
    uint32_t f_min;
    uint32_t f_max;
    uint8_t  mod;           /* MOD_FM / MOD_AM / MOD_USB */
    bool     tx;
    bool     link_ok;
    bool     dtr_ok;        /* APP_SERIAL_HOST (USB DTR) currently asserted */
    bool     seen_cmd;      /* received a CAT command since last USB enum */
    bool     tx_had_dtr;    /* DTR was asserted when TX started */
    bool     dirty;
    bool     act_blink;     /* toggled on every valid CAT command */

    /* Safety timers */
    uint32_t tx_start_ms;
    uint32_t ui_ms;

    /* CAT parser */
    char     cmd[CAT_CMD_MAX];
    uint8_t  cmd_len;
    char     dbg[CAT_DBG_LEN + 1];
} g;

static void copy_str(char *dst, const char *src, uint8_t max)
{
    uint8_t i = 0;
    while (i < max && src[i]) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static char *put_u_pad(char *dst, uint32_t v, uint8_t width)
{
    char tmp[10];
    uint8_t n = (uint8_t)(g.A->append_u32(tmp, v) - tmp);
    while (width > n) {
        *dst++ = '0';
        width--;
    }
    for (uint8_t i = 0; i < n; i++)
        *dst++ = tmp[i];
    return dst;
}

static char *put_freq11(char *dst, uint32_t f_10hz)
{
    dst = put_u_pad(dst, f_10hz, 10u);
    *dst++ = '0'; /* 1 Hz digit */
    return dst;
}

static uint8_t mod_to_kenwood(uint8_t mod)
{
    if (mod == MOD_USB) return '2';
    if (mod == MOD_AM)  return '5';
    return '4'; /* FM */
}

static void apply_freq(uint32_t f_10hz)
{
    g.A->bk_write(REG_38, (uint16_t)(f_10hz & 0xFFFFu));
    g.A->bk_write(REG_39, (uint16_t)(f_10hz >> 16));
}

static void set_af_open(bool open)
{
    const app_api_t *A = g.A;
    uint16_t r30 = A->bk_read(REG_30);
    uint16_t r47 = A->bk_read(REG_47);
    if (open) {
        A->set_af(g.mod == MOD_AM ? APP_AF_AM : APP_AF_FM);
        A->audio_path(true);
        r30 |= (uint16_t)(1u << 9);
        r47 |= (uint16_t)(1u << 8);
    } else {
        A->set_af(APP_AF_MUTE);
        A->audio_path(false);
        r30 &= (uint16_t)~(1u << 9);
        r47 &= (uint16_t)~(1u << 8);
    }
    A->bk_write(REG_30, r30);
    A->bk_write(REG_47, r47);
}

static void apply_rx(void)
{
    const app_api_t *A = g.A;
    A->radio_ctl(APP_RADIO_MODULATION, g.mod, NULL);
    A->radio_ctl(APP_RADIO_RX_PATH, g.freq, NULL);
    apply_freq(g.freq);
    set_af_open(true);
}

static void stop_tx(const char *reason)
{
    const app_api_t *A = g.A;
    if (g.tx) {
        A->tx_carrier(false);
        A->tx_end();
        A->led(false);
        g.tx = false;
        apply_rx();
        if (reason)
            copy_str(g.dbg, reason, CAT_DBG_LEN);
        g.dirty = true;
    }
}

static void start_tx(void)
{
    const app_api_t *A = g.A;
    if (g.tx)
        return;
    /* UV-K5 BK4819 hardware TX is FM-only; check tx_state and link. */
    if (g.mod != MOD_FM || A->tx_state() != 0u) {
        copy_str(g.dbg, "TX DENIED", CAT_DBG_LEN);
        g.dirty = true;
        return;
    }
    if (!g.link_ok) {
        copy_str(g.dbg, "TX NO HOST", CAT_DBG_LEN);
        g.dirty = true;
        return;
    }
    set_af_open(false);
    A->tx_set_params();
    apply_freq(g.freq);
    A->led(true);
    g.tx = true;
    g.tx_had_dtr = g.dtr_ok;
    g.tx_start_ms = A->ticks_ms();
    g.dirty = true;
}

static void cat_send(const char *s, uint16_t len)
{
    g.A->serial_write(APP_SERIAL_USB, s, len);
}

static void cat_err(void)
{
    cat_send("?;", 2u);
}

static bool parse_freq_10hz(const char *p, uint8_t len, uint32_t *out)
{
    if (len != 11u)
        return false;
    uint32_t v = 0u;
    /* First 10 digits give frequency directly in 10 Hz units (avoids /10). */
    for (uint8_t i = 0; i < 10u; i++) {
        uint8_t d = (uint8_t)(p[i] - '0');
        if (d > 9u)
            return false;
        v = v * 10u + d;
    }
    if ((uint8_t)(p[10] - '0') > 9u)
        return false;
    if (g.f_min && g.f_max && (v < g.f_min || v > g.f_max))
        return false;
    *out = v;
    return true;
}

static void handle_cmd(void)
{
    const char *c = g.cmd;
    uint8_t n = g.cmd_len;
    if (!n)
        return;

    /* Record raw command for bottom debug row */
    g.dbg[0] = 'C'; g.dbg[1] = ':'; g.dbg[2] = ' ';
    uint8_t k = 0;
    while (k < n && k < (CAT_DBG_LEN - 4u)) {
        g.dbg[3u + k] = c[k];
        k++;
    }
    g.dbg[3u + k] = ';';
    g.dbg[4u + k] = '\0';
    g.seen_cmd = true;
    g.link_ok = true;
    g.act_blink = !g.act_blink;
    g.dirty = true;

    /* ID; -> ID020; (Kenwood TS-2000) */
    if (n == 2u && c[0] == 'I' && c[1] == 'D') {
        cat_send("ID020;", 6u);
        return;
    }

    /* FA; / FA<11d>; and FB; / FB<11d>; (FB mapped to VFO A) */
    if ((c[0] == 'F') && (c[1] == 'A' || c[1] == 'B')) {
        if (n == 2u) {
            char buf[15];
            buf[0] = 'F';
            buf[1] = c[1];
            char *p = put_freq11(buf + 2, g.freq);
            *p++ = ';';
            cat_send(buf, (uint16_t)(p - buf));
            return;
        }
        uint32_t nf;
        if (parse_freq_10hz(c + 2, (uint8_t)(n - 2u), &nf)) {
            g.freq = nf;
            if (!g.tx)
                apply_rx();
            else
                apply_freq(g.freq);
            return;
        }
        cat_err();
        return;
    }

    /* FR; / FR0; (VFO A only) */
    if (c[0] == 'F' && c[1] == 'R') {
        if (n == 2u) {
            cat_send("FR0;", 4u);
            return;
        }
        if (n == 3u && c[2] == '0')
            return;
        cat_err();
        return;
    }

    /* MD; / MD<n>; (2=USB, 4=FM, 5=AM) */
    if (c[0] == 'M' && c[1] == 'D') {
        if (n == 2u) {
            char buf[4] = { 'M', 'D', (char)mod_to_kenwood(g.mod), ';' };
            cat_send(buf, 4u);
            return;
        }
        if (n == 3u) {
            uint8_t nm;
            if (c[2] == '2')      nm = MOD_USB;
            else if (c[2] == '4') nm = MOD_FM;
            else if (c[2] == '5') nm = MOD_AM;
            else { cat_err(); return; }
            if (g.tx && nm != MOD_FM)
                stop_tx("MD RX");
            g.mod = nm;
            if (!g.tx)
                apply_rx();
            return;
        }
        cat_err();
        return;
    }

    /* IF; -> 38-byte TS-2000 status response */
    if (n == 2u && c[0] == 'I' && c[1] == 'F') {
        char buf[40];
        char *p = buf;
        *p++ = 'I'; *p++ = 'F';
        p = put_freq11(p, g.freq);
        for (uint8_t i = 0; i < 5u; i++) *p++ = ' ';
        *p++ = '+'; *p++ = '0'; *p++ = '0'; *p++ = '0'; *p++ = '0'; /* P3 */
        *p++ = '0'; /* P4 RIT */
        *p++ = '0'; /* P5 XIT */
        *p++ = '0'; /* P6 Mem bank */
        *p++ = '0'; *p++ = '0'; /* P7 Mem ch */
        *p++ = g.tx ? '1' : '0'; /* P8 RX/TX */
        *p++ = (char)mod_to_kenwood(g.mod); /* P9 Mode */
        *p++ = '0'; /* P10 VFO A */
        *p++ = '0'; /* P11 Scan */
        *p++ = '0'; /* P12 Split */
        *p++ = '0'; /* P13 Tone */
        *p++ = '0'; *p++ = '0'; /* P14 Tone no */
        *p++ = '0'; /* P15 Shift */
        *p++ = ';';
        cat_send(buf, (uint16_t)(p - buf));
        return;
    }

    /* TX; / TX0; / TX1; */
    if (c[0] == 'T' && c[1] == 'X' && (n == 2u || (n == 3u && (c[2] == '0' || c[2] == '1')))) {
        start_tx();
        return;
    }

    /* RX; */
    if (n == 2u && c[0] == 'R' && c[1] == 'X') {
        stop_tx("CMD RX");
        return;
    }

    /* SM0; -> SM0<4 digits>; */
    if (n == 3u && c[0] == 'S' && c[1] == 'M' && c[2] == '0') {
        int16_t dbm = g.A->rssi_dbm();
        int32_t s = (dbm + 127) >> 1; /* approx 0..30 */
        if (s < 0) s = 0;
        if (s > 30) s = 30;
        char buf[9];
        buf[0] = 'S'; buf[1] = 'M'; buf[2] = '0';
        char *p = put_u_pad(buf + 3, (uint32_t)s, 4u);
        *p++ = ';';
        cat_send(buf, (uint16_t)(p - buf));
        return;
    }

    /* RM; -> Dummy SWR/ALC meters (UV-K5 has no SWR/ALC sensors) */
    if (n == 2u && c[0] == 'R' && c[1] == 'M') {
        cat_send("RM10000;RM30000;", 16u);
        return;
    }

    cat_err();
}

static void draw_ui(uint32_t now)
{
    const app_api_t *A = g.A;
    A->display_clear();
    A->status_clear();

    /* Status bar: title + RX/TX badge + link indicator */
    A->print_tiny("Digital CAT", 0, 0, true, true);
    A->print_inverse(g.tx ? " TX " : " RX ", 76, 0, true, true, 100);
    A->print_tiny(g.link_ok ? (g.act_blink ? "*" : "o") : "-", 112, 0, true, true);

    /* Large frequency readout + modulation label */
    A->draw_frequency(g.freq, 0, 1);
    const char *mstr = (g.mod == MOD_USB) ? "USB" : (g.mod == MOD_AM ? "AM " : "FM ");
    A->print_bold(mstr, 98, 127, 2);

    /* TX TOT bar / countdown OR RX RSSI line */
    if (g.tx) {
        uint32_t el = now - g.tx_start_ms;
        uint32_t rem = (el < CAT_TOT_MS) ? (CAT_TOT_MS - el) : 0u;
        uint8_t sec = (uint8_t)(rem / 1000u);
        uint8_t fill = (uint8_t)((rem * 88u) / CAT_TOT_MS);
        A->draw_rect(A->fb, 0, 32, 89, 40, true);
        for (uint8_t y = 33; y < 40; y++)
            if (fill) A->draw_line(A->fb, 1, y, fill, y, true);
        char tbuf[8];
        char *p = A->append_u32(tbuf, sec);
        *p++ = 's'; *p = '\0';
        A->print_tiny(tbuf, 96, 33, false, true);
    } else {
        char rbuf[24];
        char *p = rbuf;
        *p++ = 'R'; *p++ = 'S'; *p++ = 'S'; *p++ = 'I'; *p++ = ' ';
        p = A->append_i32(p, g.A->rssi_dbm());
        *p++ = 'd'; *p++ = 'B'; *p++ = 'm';
        *p = '\0';
        A->print_tiny(rbuf, 0, 34, false, true);
    }

    /* Bottom debug row: last CAT command + link state */
    A->draw_line(A->fb, 0, 45, 127, 45, true);
    A->print_tiny(g.dbg, 0, 48, false, true);

    A->blit_status();
    A->blit_full();
}

static void poll_serial(uint32_t now)
{
    const app_api_t *A = g.A;
    uint8_t st = A->serial_ctl(APP_SERIAL_USB, 0u);
    bool dtr = (st & APP_SERIAL_HOST) != 0u;
    if (st & APP_SERIAL_ENUM)
        g.seen_cmd = false;
    g.dtr_ok = dtr;
    bool host = dtr || g.seen_cmd;
    if (host != g.link_ok) {
        g.link_ok = host;
        g.dirty = true;
    }
    /* USB disconnect / error guard: drop TX immediately */
    if (g.tx) {
        if ((st & (APP_SERIAL_LOST | APP_SERIAL_TIMEOUT | APP_SERIAL_ENUM)) || (g.tx_had_dtr && !dtr))
            stop_tx("LINK DROP");
    }

    uint8_t rx[32];
    uint16_t got;
    while ((got = A->serial_read(APP_SERIAL_USB, rx, sizeof(rx))) > 0u) {
        for (uint16_t i = 0; i < got; i++) {
            uint8_t ch = rx[i];
            if (ch == '\r' || ch == '\n')
                continue;
            if (ch == ';') {
                g.cmd[g.cmd_len] = '\0';
                handle_cmd();
                g.cmd_len = 0u;
            } else if (ch >= 32u && ch < 127u) {
                if (g.cmd_len < (CAT_CMD_MAX - 1u))
                    g.cmd[g.cmd_len++] = (char)ch;
                else
                    g.cmd_len = 0u; /* overflow guard: reset parser */
            }
        }
    }
    (void)now;
}

__attribute__((section(".text.entry")))
void app_main(const app_api_t *api)
{
    g.A = api;
    g.tx = false;
    g.cmd_len = 0u;
    g.link_ok = false;
    g.dtr_ok = false;
    g.seen_cmd = false;
    g.tx_had_dtr = false;
    g.act_blink = false;
    copy_str(g.dbg, "READY", CAT_DBG_LEN);

    /* Save original radio state & query band limits */
    app_radio_info_t info;
    if (api->radio_ctl(APP_RADIO_INFO, 0u, &info) == 0) {
        g.saved_mod = info.modulation;
        g.f_min = info.f_min;
        g.f_max = info.f_max;
    } else {
        g.saved_mod = MOD_FM;
        g.f_min = 0u;
        g.f_max = 0u;
    }
    g.saved_freq  = api->rx_freq();
    g.saved_reg30 = api->bk_read(REG_30);
    g.saved_reg47 = api->bk_read(REG_47);
    g.freq = g.saved_freq;
    g.mod  = g.saved_mod;

    /* Force AF open (squelch open) so digital mode preambles are never clipped */
    apply_rx();

    /* Claim serial port immediately (blocks resident parser / K5Viewer) */
    (void)api->serial_ctl(APP_SERIAL_USB, 0u);

    g.ui_ms = api->ticks_ms();
    g.dirty = true;

    for (;;) {
        uint32_t now = api->ticks_ms();

        /* Hardware TOT guard (25 s default) */
        if (g.tx && (now - g.tx_start_ms) >= CAT_TOT_MS)
            stop_tx("TOT STOP");

        poll_serial(now);

        uint8_t key = api->get_key();
        if (key == APP_KEY_EXIT)
            break;

        if (g.dirty || (now - g.ui_ms) >= CAT_UI_MS) {
            draw_ui(now);
            g.ui_ms = now;
            g.dirty = false;
        }

        api->delay_ms(5u);
    }

    /* Safe exit: stop TX and restore saved BK4819 registers */
    stop_tx(NULL);
    set_af_open(false);
    api->radio_ctl(APP_RADIO_MODULATION, g.saved_mod, NULL);
    apply_freq(g.saved_freq);
    api->bk_write(REG_30, g.saved_reg30);
    api->bk_write(REG_47, g.saved_reg47);
}
