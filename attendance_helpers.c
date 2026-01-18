#include "attendance_helpers.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>

#include "hardware/gpio.h"   // GPIO_FUNC_PWM, gpio_set_function
#include "hardware/pwm.h"    // pwm_* APIs
#include "hardware/flash.h"
#include "hardware/sync.h"  // for critical sections



// ---- Added PWM setup like your led_buzzer.c ----
void setup_pwm(uint pin, uint freq_hz) {
    gpio_set_function(pin, GPIO_FUNC_PWM);
    uint slice = pwm_gpio_to_slice_num(pin);
    uint chan  = pwm_gpio_to_channel(pin);

    uint32_t clock = 125000000;
    uint32_t wrap  = clock / freq_hz - 1;

    pwm_set_wrap(slice, wrap);
    pwm_set_chan_level(slice, chan, wrap / 2);
    pwm_set_enabled(slice, false);
}

void buzzer_on()  { 
    pwm_set_enabled(pwm_gpio_to_slice_num(BUZZER_PIN), true);  
}

void buzzer_off() { 
    pwm_set_enabled(pwm_gpio_to_slice_num(BUZZER_PIN), false); 
}

// ==== String / UID parsing helpers ====

// Internal: build canonical "AA BB CC ..." into canon (uppercase, single spaces).
// Returns false on overflow.
static bool format_canonical(const uint8_t *uid, size_t len,
                             char *canon, size_t canon_sz) {
    size_t k = 0;
    for (size_t i = 0; i < len; ++i) {
        if (k + 2 + (i ? 1 : 0) + 1 > canon_sz) return false; // " " + 2 hex + NUL
        if (i) canon[k++] = ' ';
        static const char HEX[] = "0123456789ABCDEF";
        canon[k++] = HEX[(uid[i] >> 4) & 0xF];
        canon[k++] = HEX[uid[i] & 0xF];
    }
    canon[k] = '\0';
    return true;
}

// Internal: return nibble value [0..15] or -1 if not hex
static int hex_nibble(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20; // fold to lowercase
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    return -1;
}

// Internal: parse a line of the form "AA BB CC ...", with exactly uid_len tokens.
// - Accepts any amount of whitespace between tokens.
// - Each token must be exactly 2 hex digits (no 0x prefix).
// On success, writes uid bytes into 'out' and canonical string into 'canon' (if provided).
// Returns true on success, false on any validation error, with a message in 'errmsg'.
static bool parse_uid_line(const char *line,
                           uint8_t *out,
                           size_t uid_len,
                           char *errmsg, size_t errmsg_sz,
                           char *canon,  size_t canon_sz) {
    size_t count = 0;
    const char *p = line;

    // Scan tokens
    while (*p) {
        // skip leading whitespace
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;

        // token begins
        const char *start = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t tlen = (size_t)(p - start);

        if (count >= uid_len) {
            snprintf(errmsg, errmsg_sz, "too many tokens (>%u)", (unsigned)uid_len);
            return false;
        }
        if (tlen != 2) {
            snprintf(errmsg, errmsg_sz, "token %u has length %u (need 2)",
                     (unsigned)(count + 1), (unsigned)tlen);
            return false;
        }

        int hi = hex_nibble(start[0]);
        int lo = hex_nibble(start[1]);
        if (hi < 0 || lo < 0) {
            snprintf(errmsg, errmsg_sz, "token %u has non-hex chars",
                     (unsigned)(count + 1));
            return false;
        }
        out[count++] = (uint8_t)((hi << 4) | lo);
    }

    if (count != uid_len) {
        snprintf(errmsg, errmsg_sz, "expected %u tokens, got %u",
                 (unsigned)uid_len, (unsigned)count);
        return false;
    }

    if (canon) {
        if (!format_canonical(out, uid_len, canon, canon_sz)) {
            snprintf(errmsg, errmsg_sz, "internal: canonical buffer too small");
            return false;
        }
    }
    return true;
}

void trim_trailing(char *s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == '\r' || s[n-1] == '\n' || s[n-1] == ' ' || s[n-1] == '\t')) {
        s[--n] = '\0';
    }
}

// Process a line of user input:
// - 't', '1', '0', '?', 's', 'S' → LED control / status.
// - otherwise: treat as UID "AA BB CC ..." and push to queue via ingest_uid_bytes().
void process_input_line(const char *line, bool *pled, size_t uid_len) {
    // 1) LED controls (single-letter commands)
    if ((line[0] == 't' || line[0] == 'T') && line[1] == '\0') {
        *pled = !*pled;
        gpio_put(LED_PIN, *pled);
        printf("LED -> %d\r\n", *pled);
        return;
    }
    if ((line[0] == '1' || line[0] == '0') && line[1] == '\0') {
        *pled = (line[0] == '1');
        gpio_put(LED_PIN, *pled);
        printf("LED -> %d\r\n", *pled);
        return;
    }
    if ((line[0] == '?' || line[0] == 's' || line[0] == 'S') && line[1] == '\0') {
        printf("LED = %d  UID_LEN=%u\r\n", *pled, (unsigned)uid_len);
        return;
    }

    // 2) Flash log commands
    if (strcmp(line, "clear") == 0) {
        flash_log_clear_all();
        printf("Flash log cleared.\r\n");
        return;
    }

    if (strcmp(line, "dump") == 0) {
        dump_all_log_addresses();
        return;
    }

    // 2) UID parser path
    uint8_t uid[UID_MAX_LEN];
    char    canon[UID_MAX_LEN * 3];   // "AA " per byte + NUL (safe for 10 bytes)
    char    err[64];

    if (uid_len > UID_MAX_LEN) {
        printf("ERR: internal UID_LEN > UID_MAX_LEN\r\n");
        return;
    }

    if (parse_uid_line(line, uid, uid_len, err, sizeof err, canon, sizeof canon)) {
        printf("OK UID(%u): %s\r\n", (unsigned)uid_len, canon);
        ingest_uid_bytes(uid, uid_len);   // implemented in lab3.c
    } else {
        printf("ERR: %s\r\n", err);
    }
}

void flash_log_pack(uint16_t idx,
                    const uint8_t *uid, uint32_t uid_len,
                    const char *time_s, const char *date_s,
                    LogRecordFlash *out) {
    out->index = idx;
    // zero-fill then copy the meaningful UID bytes (g_uid_len at call-site)
    memset(out->uid, 0x00, UID_MAX_LEN);
    if (uid && uid_len <= UID_MAX_LEN)
        memcpy(out->uid, uid, uid_len);

    // time/date are fixed field widths in the record; copy with NUL clamp
    // (they’re sized exactly 9 and 11 respectively).
    if (time_s) {
        strncpy(out->time, time_s, sizeof out->time);
        out->time[sizeof out->time - 1] = '\0';
    } else {
        memcpy(out->time, "00:00:00", 9);
    }

    if (date_s) {
        strncpy(out->date, date_s, sizeof out->date);
        out->date[sizeof out->date - 1] = '\0';
    } else {
        memcpy(out->date, "YYYY-MM-DD", 11);
    }
}

void dump_all_log_addresses(void)
{
    for (uint16_t idx = 0; idx < MAX_RECORDS; ++idx) {
        const LogRecordFlash *rec = flash_log_xip_ptr(idx);
        if (flash_log_slot_is_empty(rec))
            continue; // skip empty entries

        uint32_t offs = flash_log_offset_for_index(idx);

        printf("Log[%u] @ offset 0x%08" PRIx32 " (XIP 0x%08" PRIx32 "): UID=",
               idx,
               offs,
               (uint32_t)(uintptr_t)rec);

        for (int i = 0; i < UID_MAX_LEN; ++i) {
            printf("%02X", rec->uid[i]);
        }

        // Append time/date (bounded prints: 8 chars + 10 chars)
        // time[] is "HH:MM:SS" + NUL (9), date[] is "YYYY-MM-DD" + NUL (11). :contentReference[oaicite:1]{index=1}
        printf(" TIME=%.*s DATE=%.*s\r\n", 8, rec->time, 10, rec->date);
    }
    printf("End of log dump.\r\n");
}
