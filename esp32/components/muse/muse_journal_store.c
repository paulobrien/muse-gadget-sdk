// SPDX-License-Identifier: Apache-2.0
/* One Wi-Fi-only outbox. Never format an occupied BLE queue. The NVS
 * namespace and mg_queue both participate in the normal owner sweep. */
#include "muse_journal_store.h"
#include "muse_journal.h"
#include "muse_journal_wire.h"
#include <stddef.h>
#include "muse_link.h"
#include "secure_random.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "mbedtls/platform_util.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <stdio.h>
#include <string.h>

#define MAGIC 0x314e564dU
#define PAGE 4096
#define NS "voicejournal"
#define IO_ERROR "Storage error"
typedef struct {
    uint32_t magic, frames, sent, pending, name;
    uint8_t key[32];
    int8_t cuts[J_CUTS]; /* optional suffix, only for notes with shifted cuts */
} meta_t;
enum { LEGACY_META = 52 };
_Static_assert(offsetof(meta_t, cuts) == LEGACY_META, "preserve legacy note metadata");
typedef struct {
    uint32_t magic, name, index, count;
    uint8_t encrypted[J_SECTOR_FRAMES * J_PACKET + 16];
} sector_t;
_Static_assert(sizeof(sector_t) <= PAGE, "one flash write per sector");
typedef struct {
    const esp_partition_t *part;
    meta_t meta;
    uint8_t page[PAGE] __attribute__((aligned(4)));
    unsigned next;
    psa_key_id_t key;
    bool fresh;
} store_t;

/* New random key for each recording. A sector is written once, never
 * resumed after reboot. Its index supplies a unique nonce under this key. */
static bool crypt_page(store_t *s, journal_store_t *j, unsigned index, unsigned count, bool write)
{
    if (!s->key) {
        psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&a, PSA_KEY_TYPE_AES);
        psa_set_key_usage_flags(&a, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
        psa_set_key_algorithm(&a, PSA_ALG_GCM);
        if (psa_crypto_init() != PSA_SUCCESS ||
            psa_import_key(&a, s->meta.key, sizeof(s->meta.key), &s->key) != PSA_SUCCESS) return false;
    }
    uint8_t nonce[12] = {0};
    memcpy(nonce, &index, sizeof(index));
    sector_t *p = (sector_t *)s->page;
    size_t n = 0;
    if (write) {
        p->magic = MAGIC;
        p->name = s->meta.name;
        p->index = index;
        p->count = count;
        return psa_aead_encrypt(s->key, PSA_ALG_GCM, nonce, sizeof(nonce), s->page, 16,
                                (uint8_t *)j->packets, sizeof(j->packets), p->encrypted,
                                sizeof(p->encrypted), &n) == PSA_SUCCESS && n == sizeof(p->encrypted);
    }
    return p->magic == MAGIC && p->name == s->meta.name && p->index == index &&
           p->count && p->count <= J_SECTOR_FRAMES &&
           psa_aead_decrypt(s->key, PSA_ALG_GCM, nonce, sizeof(nonce), s->page, 16,
                            p->encrypted, sizeof(p->encrypted), (uint8_t *)j->packets,
                            sizeof(j->packets), &n) == PSA_SUCCESS && n == sizeof(j->packets);
}

static bool blank(const uint8_t *p)
{
    for (unsigned i = 0; i < PAGE; ++i) if (p[i] != 0xff) return false;
    return true;
}

static bool save(nvs_handle_t h, meta_t *m)
{
    size_t bytes = LEGACY_META;
    for (unsigned k=0; k<J_CUTS; ++k) if (m->cuts[k]) bytes = sizeof(*m);
    return nvs_set_blob(h, "clip", m, bytes) == ESP_OK && nvs_commit(h) == ESP_OK;
}

static bool session(nvs_handle_t h, char out[37], bool create)
{
    uint8_t b[16];
    size_t n = sizeof(b);
    esp_err_t e = nvs_get_blob(h, "thread", b, &n);
    if (e == ESP_ERR_NVS_NOT_FOUND && create) {
        if (!secure_random(b, sizeof(b))) return false;
        b[6] = (b[6] & 15) | 64;
        b[8] = (b[8] & 63) | 128;
        if (nvs_set_blob(h, "thread", b, sizeof(b)) != ESP_OK || nvs_commit(h) != ESP_OK) return false;
    } else if (e != ESP_OK || n != sizeof(b)) return false;
    for (unsigned i = 0, k = 0; i < sizeof(b); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[k++] = '-';
        snprintf(out + k, 3, "%02x", b[i]);
        k += 2;
    }
    return true;
}

static const char *scan(store_t *s, journal_store_t *j, nvs_handle_t h)
{
    s->part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x4d, "mg_queue");
    if (!s->part || s->part->size != PAGE * J_SECTORS || s->part->address != 0xe30000)
        return "Unsupported storage";
    memset(&s->meta, 0, sizeof(s->meta));
    size_t n = sizeof(s->meta);
    esp_err_t e = nvs_get_blob(h, "clip", &s->meta, &n);
    if (e != ESP_ERR_NVS_NOT_FOUND && (e != ESP_OK || (n != LEGACY_META && n != sizeof(s->meta)) ||
        s->meta.magic != MAGIC || s->meta.frames > J_MAX)) return IO_ERROR;
    bool owned = e == ESP_OK;
    bool end = false;
    for (unsigned i = 0; i < J_SECTORS; i++) {
        if (esp_partition_read(s->part, PAGE * i, s->page, PAGE) != ESP_OK) return IO_ERROR;
        if (blank(s->page)) { end = true; continue; }
        if (!owned) return "Queue in use. Keep BLE clips.";
        if (end || !crypt_page(s, j, i, 0, false)) {
            /* A power cut during the last write may leave a torn sector.
             * Expose only the authenticated prefix. Don't adopt foreign data. */
            sector_t *p = (sector_t *)s->page;
            if (end || s->meta.frames || p->magic != MAGIC || p->name != s->meta.name ||
                p->index != i) return "Queue needs recovery";
            s->next++;
            end = true;
            continue;
        }
        unsigned frames = ((sector_t *)s->page)->count;
        s->next++;
        j->frames += frames;
        end = frames < J_SECTOR_FRAMES;
    }
    if (!owned) return NULL;
    if (s->meta.frames && s->meta.frames != j->frames) return "Incomplete storage";
    j->recovered = !s->meta.frames;
    if (s->meta.frames) memcpy(j->cuts, s->meta.cuts, sizeof(j->cuts));
    unsigned total = journal_parts(j->frames);
    unsigned pending = s->meta.pending;
    if (!journal_valid_cuts(j) || s->meta.sent > total) return IO_ERROR;
    if (pending == J_WHOLE) {
        if (s->meta.sent || !total) return IO_ERROR;
    } else if (pending && (pending > total || pending != s->meta.sent + 1)) {
        return IO_ERROR;
    }
    /* A WAV upload already in progress keeps its original boundaries. */
    j->whole = !s->meta.sent && (!pending || pending == J_WHOLE);
    j->sent = s->meta.sent;
    j->uncertain = s->meta.pending;
    snprintf(j->name, sizeof(j->name), "%08lx", (unsigned long)s->meta.name);
    if (!session(h, j->session, false)) return IO_ERROR;
    return NULL;
}

static const char *operate(store_t *s, journal_store_t *j, journal_op_t op, unsigned arg, nvs_handle_t h)
{
    meta_t *m = &s->meta;
    if (op == STORE_CHECK) return scan(s, j, h);
    if (!s->part) return IO_ERROR;
#ifdef ESP_PLATFORM
    if (op == STORE_PROBE) {
        /* Empty queue only. The single-use test key never enters NVS, and
         * the in-memory ciphertext is discarded when this worker closes. */
        if (m->magic || s->next || s->key) return IO_ERROR;
        if (!secure_random(m->key, sizeof(m->key))) return "Enable a radio first";
        if (!crypt_page(s, j, 0, 1, true)) return "Encryption unavailable";
        memset(j->packets, 0, sizeof(j->packets));
        return crypt_page(s, j, 0, 1, false) ? NULL : "Storage check failed";
    }
#endif
    if (op == STORE_BEGIN) {
        if (m->magic || s->next) return "Delete saved note first";
        if (!session(h, j->session, true) || !secure_random(m->key, sizeof(m->key)) ||
            !secure_random(&m->name, sizeof(m->name))) return "Radio needed for secure storage";
        m->magic = MAGIC;
        s->fresh = save(h, m);
        return s->fresh ? NULL : IO_ERROR;
    }
    if (m->magic != MAGIC) return IO_ERROR;
    switch (op) {
    case STORE_APPEND: {
        unsigned i = s->next;
        if (!s->fresh || i >= J_SECTORS || arg == 0 || arg > J_SECTOR_FRAMES ||
            esp_partition_read(s->part, PAGE*i, s->page, PAGE) != ESP_OK || !blank(s->page) ||
            !crypt_page(s, j, i, arg, true)) return IO_ERROR;
        s->next++;
        if (esp_partition_write(s->part, PAGE*i, s->page, PAGE) != ESP_OK) return IO_ERROR;
        return NULL;
    }
    case STORE_SEAL:
        if (!journal_valid_cuts(j)) return IO_ERROR;
        memcpy(m->cuts, j->cuts, sizeof(m->cuts));
        m->frames = j->frames;
        s->fresh = false;
        return save(h, m) ? NULL : IO_ERROR;
    case STORE_READ:
        return arg < s->next && esp_partition_read(s->part, PAGE*arg, s->page, PAGE) == ESP_OK &&
               crypt_page(s, j, arg, 0, false) ? NULL : "Cannot read note";
    case STORE_SUBMIT:
        if (!j->frames || (m->pending && m->pending != arg)) return IO_ERROR;
        if (arg == J_WHOLE ? (!j->whole || m->sent) :
            (j->whole || arg != m->sent + 1 || arg > journal_parts(j->frames))) return IO_ERROR;
        m->pending = arg;
        return save(h, m) ? NULL : IO_ERROR;
    case STORE_ACK:
        if (!arg || arg != m->pending) return IO_ERROR;
        m->pending = 0;
        m->sent = arg == J_WHOLE ? journal_parts(j->frames) : arg;
        return save(h, m) ? NULL : IO_ERROR;
    case STORE_ERASE:
        /* Erase backwards so a power cut leaves a recoverable prefix. */
        m->frames = m->pending = m->sent = 0;
        memset(m->cuts, 0, sizeof(m->cuts));
        if (!save(h, m)) return IO_ERROR;
        while (s->next) {
            if (esp_partition_erase_range(s->part, PAGE * --s->next, PAGE) != ESP_OK) return IO_ERROR;
            vTaskDelay(1);
        }
        return nvs_erase_key(h, "clip") == ESP_OK && nvs_commit(h) == ESP_OK ? NULL : IO_ERROR;
    default: return IO_ERROR;
    }
}

/* Flash operations require an internal stack. Only the voice task queues
 * requests. The worker frees its state and stack after each user action. */
typedef struct {
    journal_store_t *note;
    journal_op_t op;
    unsigned arg;
} request_t;
static QueueHandle_t requests, results;
static bool running;

static void worker(void *param)
{
    store_t *s = param;
    request_t r;
    for (;;) {
        xQueueReceive(requests, &r, portMAX_DELAY);
        if (!r.note) break;
        const char *err = "Setup changed";
        if (muse_link_setup_gate_take(500)) {
            nvs_handle_t h;
            if (muse_journal_valid() && nvs_open(NS, NVS_READWRITE, &h) == ESP_OK) {
                err = operate(s, r.note, r.op, r.arg, h);
                nvs_close(h);
            }
            muse_link_setup_gate_give();
        }
        xQueueSend(results, &err, portMAX_DELAY);
    }
    if (s->key) psa_destroy_key(s->key);
    mbedtls_platform_zeroize(s, sizeof(*s));
    free(s);
    const char *done = NULL;
    xQueueSend(results, &done, portMAX_DELAY);
    vTaskDelete(NULL);
}

const char *journal_store(journal_store_t *note, journal_op_t op, unsigned arg)
{
    if (!running) {
        if (!requests) requests = xQueueCreate(1, sizeof(request_t));
        if (!results) results = xQueueCreate(1, sizeof(const char *));
        store_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!requests || !results || !s ||
            xTaskCreate(worker, "note_store", 7168, s, 6, NULL) != pdPASS) {
            free(s);
            return "Low memory";
        }
        running = true;
    }
    request_t req = { note, op, arg };
    const char *result = IO_ERROR;
    xQueueSend(requests, &req, portMAX_DELAY);
    while (!xQueueReceive(results, &result, pdMS_TO_TICKS(500))) muse_journal_feed();
    return result;
}

void journal_store_close(void)
{
    if (running) {
        journal_store(NULL, STORE_CHECK, 0);
        running = false;
    }
}
