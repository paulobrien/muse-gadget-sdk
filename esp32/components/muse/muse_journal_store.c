// SPDX-License-Identifier: Apache-2.0
/* Shared Wi-Fi outbox. Never format an occupied BLE queue. The NVS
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
    unsigned next, free_count;
    uint16_t pages[J_SECTORS], empty[J_SECTORS];
    meta_t slots[J_SLOTS];
    char key_name[12];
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

static bool save(nvs_handle_t h, store_t *s)
{
    meta_t *m = &s->meta;
    size_t bytes = LEGACY_META;
    for (unsigned k=0; k<J_CUTS; ++k) if (m->cuts[k]) bytes = sizeof(*m);
    return nvs_set_blob(h, s->key_name, m, bytes) == ESP_OK && nvs_commit(h) == ESP_OK;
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

#if CONFIG_MUSE_SQUARE_BT_VOICE
#include <stdatomic.h>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#else
#define EXT_RAM_BSS_ATTR
#endif
/* A hint for browsing only. The storage worker owns the map. Forget can
 * race a scan, so publish only the generation observed before reading. */
static atomic_uint directory_epoch;
static EXT_RAM_BSS_ATTR struct {
    uint32_t names[J_SLOTS], frames[J_SLOTS];
    uint8_t owner[J_SECTORS]; /* 0 blank, otherwise slot + 1 */
    unsigned epoch;
    bool valid;
} directory;

void journal_directory_forget(void)
{
    atomic_fetch_add(&directory_epoch, 1);
}
#endif

static const char *scan(store_t *s, journal_store_t *j, nvs_handle_t h, unsigned action)
{
    s->part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x4d, "mg_queue");
    if (!s->part || s->part->size != PAGE * J_SECTORS || s->part->address != 0xe30000)
        return "Unsupported storage";
    /* Slot zero is the original clip. Sector headers already carry both
     * recording ID and logical index. Rebuild the map without moving data
     * or trusting an unauthenticated page for playback or erasure. */
#if CONFIG_MUSE_SQUARE_BT_VOICE
    unsigned epoch = atomic_load(&directory_epoch);
    bool browse = action == J_CHECK || action == J_NEXT;
    bool hit = browse && directory.valid && directory.epoch == epoch;
    directory.valid = false;
#endif
    unsigned vacant = J_SLOTS;
    for (unsigned k = 0; k < J_SLOTS; k++) {
        snprintf(s->key_name, sizeof(s->key_name), "clip%u", k);
        if (!k) s->key_name[4] = 0;
        meta_t *m = &s->slots[k];
        size_t n = sizeof(*m);
        esp_err_t e = nvs_get_blob(h, s->key_name, m, &n);
        if (e == ESP_ERR_NVS_NOT_FOUND) {
            if (vacant == J_SLOTS) vacant = k;
            continue;
        }
        if (e != ESP_OK || (n != LEGACY_META && n != sizeof(*m)) ||
            m->magic != MAGIC || m->frames > J_MAX) return IO_ERROR;
        for (unsigned t=0; t<k; ++t)
            if (s->slots[t].magic && s->slots[t].name == m->name) return IO_ERROR;
        j->choices[j->count++] = (journal_choice_t){
            .slot = k, .seconds = (m->frames + J_HZ - 1) / J_HZ
        };
    }
    unsigned slot = j->slot % J_SLOTS;
    if (action == J_RECORD) {
        if (vacant == J_SLOTS) return "Eight notes saved";
        slot = vacant;
    } else if (j->count) {
        if (!s->slots[slot].magic && (action == J_PLAY || action == J_DELETE || action == J_SEND))
            return "Choose a note again";
        if (action == J_NEXT) slot = (slot+1) % J_SLOTS;
        while (!s->slots[slot].magic) slot = (slot+1) % J_SLOTS;
    } else slot = 0;
    j->slot = slot;
    for (unsigned k=0; k<=slot; ++k) j->ordinal += !!s->slots[k].magic;
    s->meta = s->slots[slot];
    snprintf(s->key_name, sizeof(s->key_name), "clip%u", slot);
    if (!slot) s->key_name[4] = 0;
#if CONFIG_MUSE_SQUARE_BT_VOICE
    for (unsigned k = 0; k < J_SLOTS; ++k) {
        const meta_t *m = &s->slots[k];
        if ((m->magic && !m->frames) || m->pending) browse = false;
        if (directory.names[k] != m->name || directory.frames[k] != m->frames) hit = false;
        directory.names[k] = m->name;
        directory.frames[k] = m->frames;
    }
    hit = hit && browse;
#endif
    unsigned expected[J_SLOTS] = {0};
    for (unsigned i = 0; i < J_SECTORS; ++i) {
#if CONFIG_MUSE_SQUARE_BT_VOICE
        if (hit) {
            if (!directory.owner[i]) ++s->free_count;
            else if (directory.owner[i] == slot + 1) s->pages[s->next++] = i;
            continue;
        }
        directory.owner[i] = 0;
#endif
        if (esp_partition_read(s->part, PAGE*i, s->page, PAGE) != ESP_OK) return IO_ERROR;
        if (blank(s->page)) { s->empty[s->free_count++] = i; continue; }
        sector_t *p = (sector_t *)s->page;
        unsigned k = 0;
        while (k < J_SLOTS && (!s->slots[k].magic || s->slots[k].name != p->name)) ++k;
        if (p->magic != MAGIC || k == J_SLOTS) return "Queue in use. Keep BLE clips.";
        if (p->index != expected[k]++) return "Queue needs recovery";
#if CONFIG_MUSE_SQUARE_BT_VOICE
        directory.owner[i] = k + 1;
#endif
        if (k == slot) s->pages[s->next++] = i;
    }
#if CONFIG_MUSE_SQUARE_BT_VOICE
    directory.epoch = epoch;
    directory.valid = browse;
#endif
    j->capacity = vacant == J_SLOTS ? 0 : s->free_count * J_SECTOR_FRAMES;
    if (!s->meta.magic) return NULL;
    for (unsigned i=0; i<s->next; ++i) {
        if (esp_partition_read(s->part, PAGE*s->pages[i], s->page, PAGE) != ESP_OK) return IO_ERROR;
        if (!crypt_page(s, j, i, 0, false)) {
            /* A torn tail on an unsealed clip can be explicitly discarded. */
            if (s->meta.frames || i+1 != s->next) return "Queue needs recovery";
            break;
        }
        unsigned frames = ((sector_t *)s->page)->count;
        if (frames != J_SECTOR_FRAMES && i+1 != s->next) return IO_ERROR;
        j->frames += frames;
    }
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
    if (action == J_SEND) {
        size_t n=NOTE_TEXT_MAX;
        esp_err_t e=nvs_get_blob(h,"instructions",j->instructions,&n);
        if (e!=ESP_ERR_NVS_NOT_FOUND && (e!=ESP_OK ||
            !journal_text_valid((const uint8_t *)j->instructions,n))) return "Check note instructions";
    }
    return NULL;
}

static const char *operate(store_t *s, journal_store_t *j, journal_op_t op, unsigned arg, nvs_handle_t h)
{
    meta_t *m = &s->meta;
#if CONFIG_MUSE_SQUARE_BT_VOICE
    if (op == STORE_CHECK) {
        const char *error = scan(s, j, h, arg);
        if (error) directory.valid = false;
        return error;
    }
    if (op != STORE_PROBE) directory.valid = false;
#else
    if (op == STORE_CHECK) return scan(s, j, h, arg);
#endif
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
        if (m->magic || s->next || !s->free_count) return "No space for another note";
        if (!session(h, j->session, true) || !secure_random(m->key, sizeof(m->key)) ||
            !secure_random(&m->name, sizeof(m->name))) return "Radio needed for secure storage";
        for (unsigned k=0; k<J_SLOTS; ++k)
            if (s->slots[k].magic && s->slots[k].name == m->name) return IO_ERROR;
        m->magic = MAGIC;
        s->fresh = save(h, s);
        return s->fresh ? NULL : IO_ERROR;
    }
    if (m->magic != MAGIC) return IO_ERROR;
    switch (op) {
    case STORE_APPEND: {
        unsigned i = s->next;
        if (!s->fresh || i >= s->free_count) return IO_ERROR;
        unsigned physical = s->pages[i] = s->empty[i];
        if (arg == 0 || arg > J_SECTOR_FRAMES ||
            esp_partition_read(s->part, PAGE*physical, s->page, PAGE) != ESP_OK || !blank(s->page) ||
            !crypt_page(s, j, i, arg, true)) return IO_ERROR;
        s->next++;
        if (esp_partition_write(s->part, PAGE*physical, s->page, PAGE) != ESP_OK) return IO_ERROR;
        return NULL;
    }
    case STORE_SEAL:
        if (!journal_valid_cuts(j)) return IO_ERROR;
        memcpy(m->cuts, j->cuts, sizeof(m->cuts));
        m->frames = j->frames;
        s->fresh = false;
        return save(h, s) ? NULL : IO_ERROR;
    case STORE_READ:
        return arg < s->next && esp_partition_read(s->part, PAGE*s->pages[arg], s->page, PAGE) == ESP_OK &&
               crypt_page(s, j, arg, 0, false) ? NULL : "Cannot read note";
    case STORE_SUBMIT:
        if (!j->frames || (m->pending && m->pending != arg)) return IO_ERROR;
        if (arg == J_WHOLE ? (!j->whole || m->sent) :
            (j->whole || arg != m->sent + 1 || arg > journal_parts(j->frames))) return IO_ERROR;
        m->pending = arg;
        return save(h, s) ? NULL : IO_ERROR;
    case STORE_ACK:
        if (!arg || arg != m->pending) return IO_ERROR;
        m->pending = 0;
        m->sent = arg == J_WHOLE ? journal_parts(j->frames) : arg;
        return save(h, s) ? NULL : IO_ERROR;
    case STORE_ERASE:
        /* Erase backwards so a power cut leaves a recoverable prefix. */
        m->frames = m->pending = m->sent = 0;
        memset(m->cuts, 0, sizeof(m->cuts));
        if (!save(h, s)) return IO_ERROR;
        while (s->next) {
            if (esp_partition_erase_range(s->part, PAGE * s->pages[--s->next], PAGE) != ESP_OK) return IO_ERROR;
            vTaskDelay(1);
        }
        return nvs_erase_key(h, s->key_name) == ESP_OK && nvs_commit(h) == ESP_OK ? NULL : IO_ERROR;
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
