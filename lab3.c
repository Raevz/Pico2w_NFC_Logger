#include <stdio.h>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <stdbool.h>

//Use this command to dump flash memory to .csv file
//python dump_to_csv.py --port COM4 --strip_zero_pad

//Use this command to clear flash memory
//python clear_flash.py --port COM4 --echo

// ==== Flash Memory config ==== //
#define MAX_RECORDS 1024

#include "attendance_helpers.h" // Included after MAX_RECORDS definition to ensure value is set in this file

// ---- Flash layout sanity checks (catch layout bugs at compile time) ----

// Log record must be exactly 32 bytes, as you stated.
 _Static_assert(sizeof(LogRecordFlash) == LOG_RECORD_SIZE,
                "LogRecordFlash size mismatch (must be 32 bytes).");

// Flash page must hold an integer number of records.
_Static_assert((FLASH_PAGE_SIZE % LOG_RECORD_SIZE) == 0,
               "FLASH_PAGE_SIZE must be a multiple of LOG_RECORD_SIZE");

// Log region must be sector-aligned and sized in sectors.
_Static_assert((LOG_FLASH_OFFSET % FLASH_SECTOR_SIZE) == 0,
               "LOG_FLASH_OFFSET must be sector aligned");

_Static_assert((LOG_FLASH_SIZE_BYTES % FLASH_SECTOR_SIZE) == 0,
               "LOG_FLASH_SIZE_BYTES must be a multiple of FLASH_SECTOR_SIZE");

// Log region must be fully inside the external flash.
_Static_assert(LOG_FLASH_OFFSET + LOG_FLASH_SIZE_BYTES <= PICO_FLASH_SIZE_BYTES,
               "Log region spills past end of flash");

_Static_assert((uint32_t)MAX_RECORDS * LOG_RECORD_SIZE <= LOG_FLASH_SIZE_BYTES,
               "LOG_FLASH_SIZE_BYTES too small for MAX_RECORDS");


// Derived constant: how many records fit in a physical flash page (256 bytes on RP2040).
#define FLASH_PAGE_RECORDS (FLASH_PAGE_SIZE / LOG_RECORD_SIZE)

// Flash Memory Headers
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "pico/flash.h"
#define configNUM_CORES configNUMBER_OF_CORES


// NFC Reader Headers
#include "hardware/i2c.h"
#include "piconfc.h"
#include "piconfc_PN532.h"
#define I2C_SDA_PIN 4
#define I2C_SCL_PIN 5
#define NFC_TIMEOUT 35 // Value started at 1000ms, 20ms is too low to work, 35ms seems to work well without sacrificing speed, 50ms very consistent

// FreeRTOS Headers
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "semphr.h"

// ==== Global configuration ==== //
#define TIMER_PIN 11
#define MAX_LINE 128


// ==== Date and Time ==== // CHANGE THESE IF NEEDED
#define TIME_STR_LEN 9  // "HH:MM:SS" + NUL
#define DATE_STR_LEN 11 // "YYYY-MM-DD" + NUL

static size_t g_uid_len = 7; // default; change this is the card reader outputs different
static PicoNFCConfig g_nfc;

static bool _led = false;

// ---------------- Shared timer state ----------------
int alarm;                 // which alarm to use (0-3)
#define TIMER_TICK_US 100u // alarm_isr period in microseconds
#define SCAN_TIME_MS 1000u  // time to wait to scan after sucessfully scanning a tag
#define SEARCH_SCAN_TIME_MS 25u // time to wait between scans when searching for a tag
#define SUCCESS_TIMER_INTERVAL_MS 200u

// Time after the last new record before we flush a partial page (ms)
#define FLASH_FLUSH_TIMEOUT_MS 5050u // adjust to taste

// ==== In-RAM store  ==== //
static uint8_t g_store[MAX_RECORDS][UID_MAX_LEN];  // Record UIDs as they come in
static char g_time_str[MAX_RECORDS][TIME_STR_LEN]; // Store time strings per record
static char g_date_str[MAX_RECORDS][DATE_STR_LEN]; // Store date strings per record
static uint16_t g_count = 0;                       // Record count
// Mutex to protect RAM log state (g_store/g_time_str/g_date_str/g_count/etc.)
static SemaphoreHandle_t g_log_mutex = NULL;

// Last accepted UID (for simple duplicate rejection)
static uint8_t g_last_uid[UID_MAX_LEN];
static uint8_t g_last_uid_len = 0;

// ==== FreeRTOS queue for parsed UIDs ==== //
typedef struct
{
    uint8_t bytes[UID_MAX_LEN];
    uint8_t len; // must equal g_uid_len on enqueue
} UidMsg;

static QueueHandle_t g_uid_q = NULL;
static TaskHandle_t g_indicator_task_handle = NULL;

// -------- Flash task shared state --------
static TaskHandle_t g_flash_task_handle = NULL;

// set true whenever RAM log has data not yet written to flash
static volatile bool g_flash_dirty = false;

// number of records that have been successfully written to flash
static uint16_t g_last_flushed_count = 0;

// Get time function. Left as a placeholder for when the RTC is implemented.
static const char *get_time_str()
{
    // Get the time and return it as a string in HH:MM:SS format
    return "00:00:00";
}
// Get date function. Left as a placeholder for when the RTC is implemented.
static const char *get_date_str()
{
    // Get the date and return it as a string in YYYY-MM-DD format
    return "YYYY-MM-DD";
}

void ingest_uid_bytes(const uint8_t *uid, size_t len)
{
    if (!g_uid_q)
    {
        printf("ERR: queue not ready\r\n");
        return;
    }
    if (len > UID_MAX_LEN)
    {
        printf("ERR: UID len too large\r\n");
        return;
    }
    UidMsg m = {.len = (uint8_t)len};
    memcpy(m.bytes, uid, len);

    if (xQueueSend(g_uid_q, &m, 0) != pdPASS)
    { // Pass the user ID to the queue
        printf("ERR: UID queue full\r\n");
    }
}

// ---------------- Timer alarm ISR ----------------
void alarm_isr(void)
{
    static absolute_time_t next = 0;

    gpio_set_mask(1u << TIMER_PIN);              // ISR begins: set pin high
    hw_clear_bits(&timer_hw->intr, 1u << alarm); // clear interrupt

    int period = TIMER_TICK_US;         // read volatile once
    next = delayed_by_us(next, period); // set next IRQ time

    // fix up if next alarm in the past or too far in future
    absolute_time_t delay = absolute_time_diff_us(get_absolute_time(), next);
    if (delay > period || delay < 10)
        next = delayed_by_us(get_absolute_time(), period);

    hardware_alarm_set_target(alarm, next);

    gpio_clr_mask(1u << TIMER_PIN); // ISR ends: set pin low
}

// ================= FLASH LOG IMPLEMENTATION (APPEND-ONLY) =================
//
// - Record format: fixed 32 bytes (LogRecordFlash).
// - We treat flash as a linear array of MAX_RECORDS records.
// - Log is append-only: record 0,1,2,... up to MAX_RECORDS-1.
// - We NEVER erase sectors during normal operation.
//   Only flash_log_clear_all() does an erase (explicit "factory reset").
// - For each new record index i:
//     * Build LogRecordFlash from RAM buffers.
//     * Read the containing 256-byte flash page into a RAM buffer.
//     * Fill the record slot if it is still empty.
//     * Program that single page.
// - This minimises wear and keeps interrupt-off time short.

// ---- Flash-safe callbacks for pico_flash ----

typedef struct {
    uint32_t offset;
    const uint8_t *data;
    size_t size;
} FlashProgParams;

// Erase callback: runs with XIP off, interrupts suppressed, other core locked out.
static void __not_in_flash_func(call_flash_erase_region)(void *param)
{
    gpio_put(FLASH_TIMER_PIN, 1); // Indicate flash operation start (for measurement)
    uint32_t offset = (uint32_t)(uintptr_t)param;
    // LOG_FLASH_SIZE_BYTES is constant in your code
    flash_range_erase(offset, LOG_FLASH_SIZE_BYTES);
    gpio_put(FLASH_TIMER_PIN, 0); // Indicate flash operation end
}

// Program callback: runs with XIP off, interrupts suppressed, other core locked out.
static void __not_in_flash_func(call_flash_program_page)(void *param)
{
    gpio_put(FLASH_TIMER_PIN, 1); // Indicate flash operation start (for measurement)
    FlashProgParams *p = (FlashProgParams *)param;
    flash_range_program(p->offset, p->data, p->size);
    gpio_put(FLASH_TIMER_PIN, 0); // Indicate flash operation end
}


// Erase the whole log region
// Call using the "clear" command in serial interface
void flash_log_clear_all(void)
{
    printf("FLASH: clear requested\r\n");
    
    //gpio_put(FLASH_TIMER_PIN, 1); // Indicate flash operation start (for measurement)

    int rc = flash_safe_execute(
        call_flash_erase_region,
        (void *)(uintptr_t)LOG_FLASH_OFFSET,
        UINT32_MAX // effectively "no timeout"; you can tighten this later
    );

    printf("FLASH: cleared successfully\r\n");
    //gpio_put(FLASH_TIMER_PIN, 0); // Indicate flash operation end

    if (rc != PICO_OK)
    {
        printf("FLASH: erase FAILED, rc=%d\r\n", rc);
        return; // Don't touch RAM mirrors if erase failed
    }

    // Reset RAM mirrors under mutex
    xSemaphoreTake(g_log_mutex, portMAX_DELAY);

    memset(g_store,     0, sizeof g_store);
    memset(g_time_str,  0, sizeof g_time_str);
    memset(g_date_str,  0, sizeof g_date_str);

    g_count              = 0;
    g_last_flushed_count = 0;
    g_flash_dirty        = false;

    memset(g_last_uid, 0, sizeof g_last_uid);
    g_last_uid_len = 0;

    xSemaphoreGive(g_log_mutex);

    printf("FLASH: log region ERASED, RAM mirrors cleared\r\n");
}


// Scan flash at boot, rebuild in-RAM mirrors, and determine how many
// records already exist. We do NOT erase; we truncate on inconsistency.
void flash_log_init_from_flash(uint16_t *out_existing_count)
{
    uint16_t count = 0;

    for (uint16_t i = 0; i < MAX_RECORDS; ++i)
    {
        const LogRecordFlash *rec = flash_log_xip_ptr(i);

        if (flash_log_slot_is_empty(rec))
        {
            // First empty slot -> end of log.
            break;
        }

        if (rec->index != i)
        {
            // Something unexpected in flash; stop here instead of trying
            // to be clever.
            printf("FLASH: inconsistent record at %u (stored index=%u), truncating\r\n",
                   (unsigned)i, (unsigned)rec->index);
            break;
        }

        // Rebuild RAM mirrors.

        memcpy(g_store[i], rec->uid, UID_MAX_LEN);

        memcpy(g_time_str[i], rec->time, TIME_STR_LEN);
        g_time_str[i][TIME_STR_LEN - 1] = '\0';

        memcpy(g_date_str[i], rec->date, DATE_STR_LEN);
        g_date_str[i][DATE_STR_LEN - 1] = '\0';

        ++count;
    }

    g_count = count;
    g_last_flushed_count = count;

    if (out_existing_count)
    {
        *out_existing_count = count;
    }

    printf("FLASH: init found %u existing record(s)\r\n", (unsigned)count);
}

// Write a single physical flash page that contains records starting at page_base_idx.
// It will update records in [first_idx_to_write, last_idx_to_write) that belong to this page,
// leaving other slots untouched (just copied from flash).
void flash_log_program_page(uint16_t page_base_idx,
                                   uint16_t first_idx_to_write,
                                   uint16_t last_idx_to_write)
{
    const uint16_t per_page = FLASH_PAGE_RECORDS;
    uint16_t page_end_idx = page_base_idx + per_page;
    if (page_end_idx > MAX_RECORDS)
    {
        page_end_idx = MAX_RECORDS;
    }

    // Clamp write range to this page.
    if (first_idx_to_write < page_base_idx)
    {
        first_idx_to_write = page_base_idx;
    }
    if (last_idx_to_write > page_end_idx)
    {
        last_idx_to_write = page_end_idx;
    }
    if (first_idx_to_write >= last_idx_to_write)
    {
        return; // nothing to do for this page
    }

    uint32_t page_offs = flash_log_offset_for_index(page_base_idx);

    if (page_offs % FLASH_PAGE_SIZE != 0 ||
        page_offs + FLASH_PAGE_SIZE > LOG_FLASH_OFFSET + LOG_FLASH_SIZE_BYTES ||
        page_offs + FLASH_PAGE_SIZE > PICO_FLASH_SIZE_BYTES)
    {
        printf("FATAL: bad page_offs=0x%08" PRIx32
               " (page_size=%u, log_start=0x%08lx, log_size=0x%08lx, flash_size=%u)\r\n",
               page_offs,
               (unsigned)FLASH_PAGE_SIZE,
               (unsigned long)LOG_FLASH_OFFSET,
               (unsigned long)LOG_FLASH_SIZE_BYTES,
               (unsigned)PICO_FLASH_SIZE_BYTES);
        for (;;);
    }// stop

    // Snapshot existing page contents
    uint8_t page_buf[FLASH_PAGE_SIZE];
    const uint8_t *page_flash_ptr = (const uint8_t *)(XIP_BASE + page_offs);
    memcpy(page_buf, page_flash_ptr, FLASH_PAGE_SIZE);

    // Fill needed slots in this page
    for (uint16_t idx = first_idx_to_write; idx < last_idx_to_write; ++idx)
    {
        uint16_t slot_in_page = idx - page_base_idx;
        LogRecordFlash *slot = (LogRecordFlash *)(page_buf +
                                                  slot_in_page * LOG_RECORD_SIZE);

        // If slot already has a valid record, don't touch it.
        if (!flash_log_slot_is_empty(slot))
        {
            continue;
        }

        xSemaphoreTake(g_log_mutex, portMAX_DELAY);
        LogRecordFlash rec;
        flash_log_pack(idx,
                       g_store[idx],
                       g_uid_len,
                       g_time_str[idx],
                       g_date_str[idx],
                       &rec);
        *slot = rec;
        xSemaphoreGive(g_log_mutex);
    }

        printf("FLASH: about to program page at 0x%08" PRIx32 "\r\n", page_offs);

        // Prepare parameters for the callback.
        // page_buf is a local stack array; it's valid for the entire duration of this function
        FlashProgParams params = {
            .offset = page_offs,
            .data = page_buf,
            .size = FLASH_PAGE_SIZE,
        };

        //gpio_put(FLASH_TIMER_PIN, 1); // Indicate flash operation start (for measurement)

        // Program the page once, but only when pico_flash has made it safe to do so.
        int rc = flash_safe_execute(
            call_flash_program_page,
            &params,
            UINT32_MAX // no timeout for now; adjust if you want failure instead of blocking
        );

        //gpio_put(FLASH_TIMER_PIN, 0); // Indicate flash operation end

        if (rc != PICO_OK)
        {
            printf("FLASH: program FAILED, rc=%d at 0x%08" PRIx32 "\r\n", rc, page_offs);
            return;
        }

        printf("FLASH: program done for page at 0x%08" PRIx32 "\r\n", page_offs);
}

// Flush any NEW records [from, to) to flash in page-sized chunks.
// This function is now page-aware and will program each physical page
// at most once per call.
void flash_log_flush_range(uint16_t from, uint16_t to)
{
    if (to > MAX_RECORDS)
    {
        to = MAX_RECORDS;
    }
    if (from >= to)
    {
        return;
    }

    const uint16_t per_page = FLASH_PAGE_RECORDS;
    uint16_t cur = from;

    while (cur < to)
    {
        uint16_t page_idx = cur / per_page;
        uint16_t page_base_idx = page_idx * per_page;
        uint16_t page_end_idx = page_base_idx + per_page;
        if (page_end_idx > MAX_RECORDS)
        {
            page_end_idx = MAX_RECORDS;
        }

        // We need to ensure that any records in [from, to) which lie in this page
        // are written.
        uint16_t first = from;
        uint16_t last = to;
        if (first < page_base_idx)
            first = page_base_idx;
        if (last > page_end_idx)
            last = page_end_idx;

        flash_log_program_page(page_base_idx, first, last);

        cur = page_end_idx; // move to next page
    }

    printf("FLASH: flushed records [%u, %u)\r\n",
           (unsigned)from, (unsigned)to);
}

// Background flash task: buffer up to a full page (8 records) before writing.
// If fewer than 8 records arrive and no new scans appear for FLASH_FLUSH_TIMEOUT_MS,
// it flushes the partial page.
void flash_task(void *pvParameters)
{
    (void)pvParameters;

    const TickType_t timeout_ticks = pdMS_TO_TICKS(FLASH_FLUSH_TIMEOUT_MS);
    const uint16_t per_page = FLASH_PAGE_RECORDS;

    for (;;)
    {
        // 1) Wait until at least one new record has been logged.
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        for (;;)
        {
            xSemaphoreTake(g_log_mutex, portMAX_DELAY);
            uint16_t start = g_last_flushed_count;
            uint16_t end = g_count;
            uint16_t pending = (end >= start) ? (end - start) : 0;
            xSemaphoreGive(g_log_mutex);

            if (pending == 0)
            {
                // Nothing new to write; go back to top-level wait.
                xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                g_flash_dirty = false;
                xSemaphoreGive(g_log_mutex);
                break;
            }

            // If we have at least one full page of new records, flush that page immediately.
            if (pending >= per_page)
            {
                uint16_t to = start + per_page;
                if (to > end)
                {
                    to = end;
                }

                flash_log_flush_range(start, to);
                xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                g_last_flushed_count = to;
                xSemaphoreGive(g_log_mutex);

                // There might still be more than one page pending; loop and re-check.
                continue;
            }

            // Here: 0 < pending < per_page. Wait for either:
            //  - more notifications (more scans), or
            //  - timeout with no new scans.
            BaseType_t notified = ulTaskNotifyTake(pdTRUE, timeout_ticks);

            if (notified == pdFALSE)
            {
                // Timeout: flush whatever we have now
                xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                start = g_last_flushed_count;
                end = g_count;
                xSemaphoreGive(g_log_mutex);

                if (end > start)
                {

                    flash_log_flush_range(start, end);

                    xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                    g_last_flushed_count = end;
                    g_flash_dirty        = false;
                    xSemaphoreGive(g_log_mutex);
                    printf("FLASH: g_flushcount\r\n");
                }
                xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                g_flash_dirty = false;
                xSemaphoreGive(g_log_mutex);
                printf("FLASH: g_flash_dirty = false\r\n");

                break; // back to outer wait for next burst of records
            }

            // Got at least one new notification before timeout; go around the
            // inner loop and see if we now have a full page to flush.
        }
    }
}

// ---------------- Timer setup task ----------------
void timer_task(void *pvParameters)
{
    (void)pvParameters;

    // set up timer output pin (for 'scope)
    gpio_init(TIMER_PIN);
    gpio_set_dir(TIMER_PIN, true);

    // get a free timer alarm (0-3) and its ISR (also 0-3)
    alarm = hardware_alarm_claim_unused(true);
    int irq = timer_hardware_alarm_get_irq_num(timer_hw, alarm);

    // set ISR, IRQ at highest priority, and enable on NVIC and alarm
    irq_set_exclusive_handler(irq, alarm_isr);
    irq_set_priority(irq, 0);
    irq_set_enabled(irq, true);
    hw_set_bits(&timer_hw->inte, 1u << alarm);

    alarm_isr();

    vTaskDelete(NULL); // all done
}

// Task that turns LED/buzzer on for a fixed interval after each successful scan
void indicator_task(void *pvParameters)
{
    (void)pvParameters;

    for (;;)
    {
        // Wait until someone notifies us (successful scan)
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        // Turn indicators ON
        gpio_put(LED_PIN, 1);
        gpio_put(BUZZER_PIN, 0);
        //buzzer_on();

        // Keep them on for the configured interval
        vTaskDelay(pdMS_TO_TICKS(SUCCESS_TIMER_INTERVAL_MS));

        // Turn indicators OFF
        gpio_put(LED_PIN, 0);
        gpio_put(BUZZER_PIN, 1);
        //buzzer_off();
    }
}

// ---------------- Serial task: toggle/set LED ----------------
void serial_task(void *pvParameters)
{
    (void)pvParameters;

    printf("\nSerial input ready.\n"
           "  Commands: 't' toggle, '1' on, '0' off, '?' status\n"
           "  Otherwise: any newline-terminated text is accepted as a string.\n");

    static char line_buf[MAX_LINE];
    size_t idx = 0;

    for (;;)
    {
        int ch = getchar_timeout_us(0); // non-blocking
        if (ch != PICO_ERROR_TIMEOUT)
        {
            if (ch == '\r' || ch == '\n')
            {
                // End of line: terminate, trim, and process
                line_buf[idx] = '\0';
                trim_trailing(line_buf);
                if (idx > 0)
                {
                    process_input_line(line_buf, &_led, g_uid_len);
                }
                idx = 0; // reset for next line
            }
            else if (ch == 8 || ch == 127)
            {
                // Backspace/Delete
                if (idx > 0)
                    idx--;
            }
            else if (isprint((unsigned char)ch) || ch == '\t')
            {
                if (idx + 1 < sizeof(line_buf))
                {
                    line_buf[idx++] = (char)ch;
                }
                else
                {
                    // Line too long; terminate, report, and reset
                    line_buf[idx] = '\0';
                    printf("ERR: line too long (>%u). Dropping.\r\n", (unsigned)MAX_LINE - 1);
                    idx = 0;
                }
            }
            else
            {
                // ignore other control chars
            }
        }

        // Yield CPU; timer continues via hardware alarm/ISR
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void logger_task(void *pvParameters)
{
    (void)pvParameters;

    printf("Logger ready: cap=%d UID_LEN=%u\r\n",
           MAX_RECORDS, (unsigned)g_uid_len);

    for (;;)
    {
        UidMsg m;
        if (xQueueReceive(g_uid_q, &m, pdMS_TO_TICKS(250)) == pdPASS)
        {
            // Defensive: ensure runtime UID len matches configured width
            if (m.len != g_uid_len)
            {
                printf("ERR: UID len %u != configured %u\r\n",
                       (unsigned)m.len, (unsigned)g_uid_len);
                continue;
            }
            //xSemaphoreTake(g_log_mutex, portMAX_DELAY);
            uint16_t count = g_count;
            // Simple duplicate rejection: compare to last accepted UID
            if (g_last_uid_len == m.len &&
                memcmp(g_last_uid, m.bytes, m.len) == 0)
            {
                printf("[REJECT] duplicate of last UID\r\n");
                continue;
            }
            //xSemaphoreGive(g_log_mutex);

            if (count < MAX_RECORDS)
            {
                xSemaphoreTake(g_log_mutex, portMAX_DELAY);
                // Store UID
                memcpy(g_store[count], m.bytes, m.len);

                // Get, store, and print the time in the same index
                const char *ts = get_time_str();
                strncpy(g_time_str[count], ts, TIME_STR_LEN);
                g_time_str[count][TIME_STR_LEN - 1] = '\0';
                printf("TIME: %s\r\n", g_time_str[count]);

                // Get, store, and print the date in the same index
                const char *ds = get_date_str();
                strncpy(g_date_str[count], ds, DATE_STR_LEN);
                g_date_str[count][DATE_STR_LEN - 1] = '\0';
                printf("DATE: %s\r\n", g_date_str[count]);

                // Increment count
                g_count = count + 1;

                // Update last-UID state for next duplicate check
                memcpy(g_last_uid, m.bytes, m.len);
                g_last_uid_len = m.len;

                // Mark that flash needs updating and wake the flash task (if created)
                g_flash_dirty = true;

                xSemaphoreGive(g_log_mutex);

                if (g_flash_task_handle != NULL)
                {
                    (void)xTaskNotifyGive(g_flash_task_handle);
                }

                printf("ACCEPT -> %u/%u\r\n",
                       (unsigned)g_count,
                       (unsigned)MAX_RECORDS);
            }
            else
            {
                // Full and not a duplicate
                printf("REJECT (store full: %u/%u)\r\n",
                       (unsigned)g_count,
                       (unsigned)MAX_RECORDS);
            }
        }
        else
        {
            // idle tick; nothing to do
        }
    }
}

void nfc_task(void *pvParameters){
    (void)pvParameters;

    // Small bring-up delay so stdio is ready
    vTaskDelay(pdMS_TO_TICKS(500));

    printf("NFC task starting (I2C0 on GP4/GP5)...\r\n");

    // Optional: force I2C pins and run a quick scan, like your debug code
    i2c_init(i2c0, 100000);
    gpio_set_function(I2C_SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(I2C_SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(I2C_SDA_PIN);
    gpio_pull_up(I2C_SCL_PIN);

    //printf("[I2C SCAN] SDA=GP4  SCL=GP5\r\n");
    // for (int addr = 1; addr < 127; addr++) {
    //     uint8_t rx;
    //     int ok = i2c_read_blocking(i2c0, addr, &rx, 1, false);
    //     if (ok >= 0) {
    //         printf("[I2C SCAN] Found device at 0x%02X\r\n", addr);
    //     }
    // }
    //printf("[I2C SCAN] Done\r\n");

    // Init PN532 via piconfc (this also calls SAMConfiguration internally)
    printf("[NFC] Calling piconfc_init...\r\n");
    bool ok = piconfc_init(&g_nfc, i2c0, I2C_SDA_PIN, I2C_SCL_PIN);
    printf("[NFC] piconfc_init returned: %d\r\n", ok);
    if (!ok)
    {
        printf("[NFC] ERROR: piconfc_init FAILED. Check wiring.\r\n");
        vTaskDelete(NULL);
    }

    // Optional firmware check
    float fw = piconfc_PN532_firmwareVersion(&g_nfc);
    printf("[NFC] PN532 firmware: %.2f\r\n", fw);
    if (fw <= 0.0f)
    {
        printf("[NFC] ERROR: PN532 not detected.\r\n");
        vTaskDelete(NULL);
    }

    // Print the ready message with scan time for user FYI and debug
    printf("[NFC] Ready. Will scan every %d ms.\r\n", SCAN_TIME_MS);

    for (;;)
    {

        uint8_t uid[UID_MAX_LEN] = {0};
        uint8_t uid_len = 0;

        bool got = piconfc_PN532_readPassiveTargetID(
            &g_nfc, PN532_BAUD_ISO14443A, uid, &uid_len, NFC_TIMEOUT /* ms timeout */
        );

        if (got && uid_len == g_uid_len && uid_len > 0)
        {
            printf("\n");
            printf("[SUCCESS] Tag detected!\nUID: ");
            for (int i = 0; i < uid_len; i++)
                printf("%02X ", uid[i]);
            printf("\n");

            // Indicate success via indicator task
            if (g_indicator_task_handle != NULL)
            {
                (void)xTaskNotifyGive(g_indicator_task_handle);
            }

            // Pass UID to logger task
            ingest_uid_bytes(uid, uid_len);

            vTaskDelay(pdMS_TO_TICKS(SCAN_TIME_MS));
        }
        vTaskDelay(pdMS_TO_TICKS(SEARCH_SCAN_TIME_MS)); // small delay to avoid busy loop when no tag
    }
}

// //Test script to find the flash log functions
extern uint32_t ADDR_PERSISTENT[];
#define ADDR_PERSISTENT_BASE_ADDR     (ADDR_PERSISTENT)
void print_flash_layout(void)
{
    extern uint8_t __flash_binary_end; // defined by the default memmap
    uint32_t bin_end_off =
        (uint32_t)((uintptr_t)&__flash_binary_end - XIP_BASE);


    printf("XIP_BASE           = 0x%08X\r\n", (unsigned)XIP_BASE);
    printf("PICO_FLASH_SIZE   = %u\r\n", (unsigned)PICO_FLASH_SIZE_BYTES);
    printf("BIN END OFFSET   = 0x%08lX\r\n", (unsigned long)bin_end_off);
    printf("LOG FLASH OFFSET = 0x%08lX\r\n", (unsigned long)LOG_FLASH_OFFSET);
    printf("LOG FLASH SIZE   = 0x%08lX\r\n", (unsigned long)LOG_FLASH_SIZE_BYTES);

    if (bin_end_off > LOG_FLASH_OFFSET)
    {
        printf("WARNING: binary overlaps log region!\r\n");
    }
}

int main(void)
{

    stdio_init_all();
    bool failure = false;

    // Memory Testing
     uint32_t address = (uint32_t)ADDR_PERSISTENT_BASE_ADDR;
     char addr[80];
     sprintf(addr, "\n\n***Persistent data address: 0x%08X***\n", address);
     printf("%s", addr);
    dump_all_log_addresses();
    print_flash_layout();

    // set up LED GPIO pin
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, true);
    gpio_put(LED_PIN, _led);

    // set up LED GPIO pin
    gpio_init(FLASH_TIMER_PIN);
    gpio_set_dir(FLASH_TIMER_PIN, true);
    gpio_put(FLASH_TIMER_PIN, 0);

    // Init buzzer PWM once
    //setup_pwm(BUZZER_PIN, PWM_FREQ_HZ);
    //buzzer_off();

    //PWM buzzer kept breaking :( 
    gpio_init(BUZZER_PIN);
    gpio_set_dir(BUZZER_PIN, true);
    gpio_put(BUZZER_PIN, 1);

    // Create UID queue (depth 16 messages)
    g_uid_q = xQueueCreate(16, sizeof(UidMsg));

    // Failure to create queue, flash LED to indicate failure
    if (!g_uid_q)
    {
        printf("FATAL: failed to create UID queue\r\n");
        failure = true;
    }

    g_log_mutex = xSemaphoreCreateMutex();
    if (g_log_mutex == NULL)
    {
        printf("FATAL: failed to create log mutex\r\n");
        failure = true;
    }

    // Initialise flash-backed attendance log from existing flash contents.
    uint16_t existing = 0;
    flash_log_init_from_flash(&existing);
    printf("FLASH: log initialised with %u existing record(s)\r\n",
           (unsigned)existing);

    // If any failure occurred during intitialization, flash LED to indicate failure and stop there
    if (failure == true)
    {
        while (1)
        {
            gpio_put(LED_PIN, 1);
            sleep_ms(200);
            gpio_put(LED_PIN, 0);
            sleep_ms(200);
        }
    }

    // Create tasks
    xTaskCreate(timer_task,  "Timer_Task",  1024, NULL, 1, NULL);
    xTaskCreate(nfc_task, "NFC_Task", 2048, NULL, 5, NULL);
    xTaskCreate(serial_task, "Serial_Task", 1024, NULL, 3, NULL);
    xTaskCreate(logger_task, "Logger_Task", 1024, NULL, 3, NULL);
    xTaskCreate(flash_task, "Flash_Task", 2048, NULL, 2, &g_flash_task_handle);
    xTaskCreate(indicator_task, "Indicator_Task", 1024, NULL, 1, &g_indicator_task_handle);

    vTaskStartScheduler();

    // Failure to start scheduler, flash LED to indicate failure
    printf("FATAL: failed to start FreeRTOS scheduler\r\n");
    while (1)
    {
        gpio_put(LED_PIN, 1);
        sleep_ms(200);
        gpio_put(LED_PIN, 0);
        sleep_ms(200);
    }
}
