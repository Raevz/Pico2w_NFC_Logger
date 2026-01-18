#ifndef ATTENDANCE_HELPERS_H
#define ATTENDANCE_HELPERS_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <inttypes.h>
#include "pico/stdlib.h"    // gpio_put, XIP_BASE, PICO_FLASH_SIZE_BYTES
#include "pico/types.h"     // 'uint'
#include "hardware/flash.h" // FLASH_SECTOR_SIZE, FLASH_PAGE_SIZE

// ==== Shared configuration ====

// Defined in the linker script as ORIGIN(FLASH_PERSISTENT)
extern uint32_t ADDR_PERSISTENT[];


// UID length limit (must match lab3.c)
#ifndef UID_MAX_LEN
#define UID_MAX_LEN 10      // supports your 4/7/10-byte tags
#endif

// Max number of log records the system supports.
// If lab3.c defines MAX_RECORDS before including this header, that wins.
#ifndef MAX_RECORDS
#define MAX_RECORDS 1024
#endif

// Hardware pins
#define BUZZER_PIN   13
#define PWM_FREQ_HZ  2000
#define LED_PIN      16
#define FLASH_TIMER_PIN 17 // This pin used to measure the time lost during flash operations

#define LOG_RECORD_SIZE          32
#define LOG_FLASH_SECTOR_SIZE    FLASH_SECTOR_SIZE
#define LOG_RECORDS_PER_SECTOR   (LOG_FLASH_SECTOR_SIZE / LOG_RECORD_SIZE)

/*
 * Total size of the reserved persistent region at top of flash.
 * MUST match __PERSISTENT_STORAGE_LEN in the linker script.
 * Currently 256 KiB.
 */
#define LOG_PERSISTENT_TOTAL_BYTES   (256u * 1024u)

/*
 * Usable log size: MAX_RECORDS records of 32 bytes.
 * This must fit entirely inside the persistent region.
 */
#define LOG_FLASH_SIZE_BYTES     (MAX_RECORDS * LOG_RECORD_SIZE)

/* Log region anchored at the start of the persistent block. */
#define LOG_FLASH_OFFSET         (PICO_FLASH_SIZE_BYTES - LOG_PERSISTENT_TOTAL_BYTES)
#define LOG_FLASH_BASE           (XIP_BASE + LOG_FLASH_OFFSET)

/* Sanity checks at compile time. */
_Static_assert(LOG_FLASH_SIZE_BYTES <= LOG_PERSISTENT_TOTAL_BYTES,
               "MAX_RECORDS * LOG_RECORD_SIZE exceeds reserved persistent flash");

 _Static_assert((LOG_FLASH_SIZE_BYTES % LOG_FLASH_SECTOR_SIZE) == 0,
                "LOG_FLASH_SIZE_BYTES must be a whole number of sectors");


typedef struct __attribute__((packed)) {
    uint16_t index;                    // 0xFFFF = empty, else record number
    uint8_t  uid[UID_MAX_LEN];         // raw UID bytes (first g_uid_len valid)
    char     time[9];                  // "HH:MM:SS" + NUL
    char     date[11];                 // "YYYY-MM-DD" + NUL
} LogRecordFlash;

// Sanity check: layout really is 32 B, as assumed everywhere.
_Static_assert(sizeof(LogRecordFlash) == LOG_RECORD_SIZE,
               "LogRecordFlash must be 32 bytes");

// Cheap inlines so everyone computes addresses the same way.
static inline uint32_t flash_log_offset_for_index(uint16_t idx) {
    return LOG_FLASH_OFFSET + (uint32_t)idx * LOG_RECORD_SIZE;
}

static inline const LogRecordFlash* flash_log_xip_ptr(uint16_t idx) {
    return (const LogRecordFlash*)(LOG_FLASH_BASE + (uint32_t)idx * LOG_RECORD_SIZE);
}

static inline bool flash_log_slot_is_empty(const LogRecordFlash* rec) {
    return rec->index == 0xFFFFu;
}

// Helper to pack one record from RAM fields
void flash_log_pack(uint16_t idx,
                    const uint8_t *uid, uint32_t uid_len,
                    const char *time_s, const char *date_s,
                    LogRecordFlash *out);

// Erase the entire log region (lab3.c)
void flash_log_clear_all(void);
// Dump all non-empty log entries (attendance_helpers.c)
void dump_all_log_addresses(void);

// ==== PWM / buzzer helpers ====

void setup_pwm(uint pin, uint freq_hz);
void buzzer_on(void);
void buzzer_off(void);

// ==== Serial / UID helpers ====
void ingest_uid_bytes(const uint8_t *uid, size_t len);

// Trim trailing CR/LF/space/tab in-place
void trim_trailing(char *s);

// Process a newline-terminated serial line:
//  - LED commands
//  - or "AA BB CC ..." UID → calls ingest_uid_bytes()
void process_input_line(const char *line, bool *pled, size_t uid_len);

#endif // ATTENDANCE_HELPERS_H
