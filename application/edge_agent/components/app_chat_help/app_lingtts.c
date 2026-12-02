/* SPDX-License-Identifier: Apache-2.0 */
#include "app_lingtts.h"
#include "cloud_media_internal.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "claw_paths.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lingtts_engine.h"
#include "mbedtls/sha256.h"
#include "miniz.h"

#define SLOT_SIZE (3 * 1024 * 1024)
#define MODEL_OFFSET 4096
#define DICT_OFFSET (2 * 1024 * 1024)
#define MODEL_SIZE 1832308
#define DICT_SIZE 551530
#define LOCAL_AUDIO_MAX (256 * 1024)
#define INSTALL_BUFFER 4096
#define SLOT_MAGIC UINT32_C(0x3253544c)
#define VOICE_RELEASE "https://github.com/LingCoreX-AI/LingTTS/releases/download/v0.2.0-rc2/"
#define SDK_ARCHIVE VOICE_RELEASE "lingtts-sdk-0.2.0-rc2-community.tar.gz"
#define VOICE_B_ARCHIVE VOICE_RELEASE "lingtts-voice-b-1.0.tar.gz"
#define DOWNLOAD_MIRROR "https://v4.gh-proxy.org/"
#define DOWNLOAD_MIRROR_ALT "https://gh-proxy.org/"
#define SDK_ARCHIVE_SIZE 3623410
#define VOICE_B_ARCHIVE_SIZE 1665386

static const struct {
    const char *sdk, *voice_b;
} s_sources[] = {
    { DOWNLOAD_MIRROR SDK_ARCHIVE, DOWNLOAD_MIRROR VOICE_B_ARCHIVE },
    { DOWNLOAD_MIRROR_ALT SDK_ARCHIVE, DOWNLOAD_MIRROR_ALT VOICE_B_ARCHIVE },
    { SDK_ARCHIVE, VOICE_B_ARCHIVE },
};

/* SHA-256 of the unmodified rc2 model followed by the rc2 compact dictionary. */
static const uint8_t s_hashes[][32] = {
    {0xda,0xee,0xf9,0xd7,0x76,0x2b,0x94,0x6c,0xbb,0x41,0xf8,0x94,0x73,0xfa,0xc0,0xd1,
     0xd4,0xf3,0xcc,0x24,0x70,0xf1,0x2d,0xcb,0xe6,0x64,0x94,0x5b,0xc9,0x84,0x31,0x41},
    {0x48,0xc9,0xa0,0x2e,0x9d,0xfe,0x82,0xd9,0x25,0xa3,0x78,0x2b,0xdf,0xdb,0x11,0x26,
     0x12,0xea,0x58,0x36,0x1d,0x53,0xc6,0x08,0x74,0x62,0x48,0x74,0x2e,0x24,0xfa,0xda},
};

typedef struct {
    uint32_t magic;
    uint32_t voice;
} slot_header_t;

static const esp_partition_t *s_slot;
static SemaphoreHandle_t s_lock;
static atomic_uint s_voice;
static atomic_int s_download_status;

void app_lingtts_init(void)
{
    s_slot = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "lingtts");
    if (!s_slot || s_slot->size != SLOT_SIZE) return;
    s_lock = xSemaphoreCreateMutex();
    slot_header_t header;
    if (s_lock && esp_partition_read(s_slot, 0, &header, sizeof(header)) == ESP_OK &&
            header.magic == SLOT_MAGIC && header.voice >= 1 && header.voice <= 2) {
        atomic_store(&s_voice, header.voice);
    }
}

bool app_lingtts_available(void)
{
    return s_lock != NULL;
}

unsigned app_lingtts_voice(void)
{
    return atomic_load(&s_voice);
}

static esp_err_t commit_voice(unsigned voice, mbedtls_sha256_context *hash)
{
    uint8_t digest[32];
    if (mbedtls_sha256_finish(hash, digest) != 0 ||
            memcmp(digest, s_hashes[voice - 1], sizeof(digest))) return ESP_ERR_INVALID_CRC;
    const slot_header_t header = { SLOT_MAGIC, voice };
    esp_err_t err = esp_partition_write(s_slot, 0, &header, sizeof(header));
    if (err == ESP_OK) atomic_store(&s_voice, voice);
    return err;
}

esp_err_t app_lingtts_install(unsigned voice, size_t size, app_lingtts_read_fn read, void *ctx)
{
    if (voice < 1 || voice > 2 || size != MODEL_SIZE + DICT_SIZE) return ESP_ERR_INVALID_SIZE;
    if (!s_lock || xSemaphoreTake(s_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (app_lingtts_voice()) goto done;

    uint8_t *buffer = heap_caps_malloc(INSTALL_BUFFER, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buffer) { err = ESP_ERR_NO_MEM; goto done; }
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    err = mbedtls_sha256_starts(&hash, 0) == 0 ? esp_partition_erase_range(s_slot, 0, SLOT_SIZE) : ESP_FAIL;
    for (size_t used = 0; err == ESP_OK && used < size;) {
        bool model = used < MODEL_SIZE;
        size_t chunk = (model ? MODEL_SIZE : size) - used;
        if (chunk > INSTALL_BUFFER) chunk = INSTALL_BUFFER;
        int received = read(ctx, buffer, chunk);
        if (received <= 0 || (size_t)received > chunk) { err = ESP_ERR_TIMEOUT; break; }
        size_t offset = model ? MODEL_OFFSET + used : DICT_OFFSET + used - MODEL_SIZE;
        err = esp_partition_write(s_slot, offset, buffer, received);
        if (err == ESP_OK && mbedtls_sha256_update(&hash, buffer, received) != 0) err = ESP_FAIL;
        used += received;
    }
    if (err == ESP_OK) err = commit_voice(voice, &hash);
    mbedtls_sha256_free(&hash);
    free(buffer);
done:
    xSemaphoreGive(s_lock);
    return err;
}

typedef struct {
    size_t archive_offset, slot_offset, size;
} archive_asset_t;

/* Uncompressed TAR offsets in the pinned release. The slot only commits after verifying SHA-256. */
static const archive_asset_t s_sdk_assets[] = {
    { 32768, MODEL_OFFSET, MODEL_SIZE },
    { 1866752, DICT_OFFSET, DICT_SIZE },
};
static const archive_asset_t s_voice_b_asset = { 9216, MODEL_OFFSET, MODEL_SIZE };

typedef struct {
    const char *url;
    size_t received, total;
    unsigned attempts;
    int64_t deadline;
    bool voice_b, connected, range_valid;
} archive_http_t;

static esp_err_t archive_header(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(event->header_key, "Content-Range")) {
        archive_http_t *archive = event->user_data;
        unsigned start, end, total;
        archive->range_valid = sscanf(event->header_value, "bytes %u-%u/%u", &start, &end, &total) == 3 &&
                               start == archive->received && total == archive->total &&
                               end == total - 1 && end >= start;
    }
    return ESP_OK;
}

static esp_err_t open_archive(esp_http_client_handle_t client, char *url, archive_http_t *archive)
{
    for (unsigned redirects = 0; redirects <= 3; ++redirects) {
        if (esp_http_client_get_url(client, url, INSTALL_BUFFER) != ESP_OK ||
                strncmp(url, "https://", 8)) return ESP_ERR_INVALID_RESPONSE;
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) return err;
        archive->range_valid = false;
        int64_t length = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (length >= 0 && (archive->received ? status == 206 && archive->range_valid :
                status == 200 && (!length || length == archive->total))) return ESP_OK;
        if (status < 300 || status > 399) {
            ESP_LOGW("lingtts", "Archive server returned HTTP %d", status);
            return ESP_ERR_INVALID_RESPONSE;
        }
        err = esp_http_client_set_redirection(client);
        esp_http_client_close(client);
        if (err != ESP_OK) return err;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static int read_archive(esp_http_client_handle_t client, archive_http_t *archive, char *buffer)
{
    const unsigned source_count = sizeof(s_sources) / sizeof(*s_sources);
    while (esp_timer_get_time() < archive->deadline && archive->received < archive->total) {
        if (!archive->connected) {
            if (archive->attempts >= source_count * 2) break;
            unsigned source = archive->attempts++ % source_count;
            archive->url = archive->voice_b ? s_sources[source].voice_b : s_sources[source].sdk;
            esp_err_t err = esp_http_client_set_url(client, archive->url);
            if (err == ESP_OK && archive->received) {
                char range[32];
                snprintf(range, sizeof(range), "bytes=%u-", (unsigned)archive->received);
                err = esp_http_client_set_header(client, "Range", range);
            }
            if (err == ESP_OK) err = open_archive(client, buffer, archive);
            if (err != ESP_OK) {
                ESP_LOGW("lingtts", "Cannot open %s at %u: %s", archive->url,
                         (unsigned)archive->received, esp_err_to_name(err));
                esp_http_client_close(client);
                continue;
            }
            archive->connected = true;
        }
        size_t remaining = archive->total - archive->received;
        int bytes = esp_http_client_read(client, buffer, remaining < INSTALL_BUFFER ? remaining : INSTALL_BUFFER);
        if (bytes > 0) {
            archive->received += bytes;
            return bytes;
        }
        ESP_LOGW("lingtts", "Connection interrupted after %u bytes", (unsigned)archive->received);
        archive->connected = false;
        esp_http_client_close(client);
    }
    return 0;
}

static esp_err_t write_download_block(size_t offset, const uint8_t *data, size_t size, uint8_t *buffer)
{
    // Stage writes in internal RAM so Flash can program full pages from the PSRAM window.
    for (size_t used = 0; used < size;) {
        size_t chunk = size - used < INSTALL_BUFFER ? size - used : INSTALL_BUFFER;
        memcpy(buffer, data + used, chunk);
        esp_err_t err = esp_partition_write(s_slot, offset + used, buffer, chunk);
        if (err != ESP_OK) return err;
        used += chunk;
    }
    return ESP_OK;
}

static esp_err_t download_archive(bool voice_b, const archive_asset_t *assets, size_t count,
                                  mbedtls_sha256_context *hash)
{
    archive_http_t archive = {
        .total = voice_b ? VOICE_B_ARCHIVE_SIZE : SDK_ARCHIVE_SIZE,
        .voice_b = voice_b,
        .deadline = esp_timer_get_time() + 600 * 1000000LL,
    };
    const esp_http_client_config_t config = {
        .url = voice_b ? s_sources[0].voice_b : s_sources[0].sdk,
        .timeout_ms = 10000, .disable_auto_redirect = true,
        .buffer_size = INSTALL_BUFFER, .buffer_size_tx = 2048,
        .event_handler = archive_header, .user_data = &archive,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    tinfl_decompressor *inflater = malloc(sizeof(*inflater));
    uint8_t *window = heap_caps_malloc(TINFL_LZ_DICT_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!window) window = malloc(TINFL_LZ_DICT_SIZE);
    uint8_t *input = malloc(INSTALL_BUFFER);
    uint8_t *staging = heap_caps_malloc(INSTALL_BUFFER, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    esp_err_t err = ESP_ERR_NO_MEM;
    size_t archive_pos = 0;
    if (!client || !inflater || !window || !input || !staging) goto done;

    int bytes = read_archive(client, &archive, (char *)input);
    if (bytes <= 0) { err = ESP_ERR_TIMEOUT; goto done; }
    size_t in = 10;
    err = ESP_ERR_INVALID_RESPONSE;
    if (bytes < 10 || memcmp(input, "\x1f\x8b\x08", 3) || (input[3] & ~8)) goto done;
    if (input[3] & 8) {
        const uint8_t *name_end = memchr(input + in, 0, bytes - in);
        if (!name_end) goto done;
        in = name_end - input + 1;
    }
    tinfl_init(inflater);
    for (size_t asset = 0; asset < count;) {
        if (in == (size_t)bytes) {
            bytes = read_archive(client, &archive, (char *)input);
            if (bytes <= 0) { err = ESP_ERR_TIMEOUT; break; }
            in = 0;
        }
        size_t out = archive_pos % TINFL_LZ_DICT_SIZE;
        size_t written = TINFL_LZ_DICT_SIZE - out;
        size_t consumed = (size_t)bytes - in;
        tinfl_status status = tinfl_decompress(inflater, input + in, &consumed, window, window + out,
                                               &written, TINFL_FLAG_HAS_MORE_INPUT);
        in += consumed;
        if (status < 0 || (!consumed && !written)) { err = ESP_ERR_INVALID_RESPONSE; break; }
        size_t end = archive_pos + written;
        while (written && asset < count && end > assets[asset].archive_offset) {
            const archive_asset_t *entry = &assets[asset];
            size_t start = archive_pos > entry->archive_offset ? archive_pos : entry->archive_offset;
            size_t asset_end = entry->archive_offset + entry->size;
            size_t stop = end < asset_end ? end : asset_end;
            const uint8_t *data = window + out + start - archive_pos;
            err = write_download_block(entry->slot_offset + start - entry->archive_offset, data, stop - start, staging);
            if (err != ESP_OK) goto done;
            if (mbedtls_sha256_update(hash, data, stop - start) != 0) { err = ESP_FAIL; goto done; }
            if (stop != asset_end) break;
            ++asset;
        }
        archive_pos = end;
        err = asset == count ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
        if (status == TINFL_STATUS_DONE) break;
    }
done:
    if (err != ESP_OK) ESP_LOGW("lingtts", "Download failed, %u bytes received, %u unpacked: %s",
                                (unsigned)archive.received, (unsigned)archive_pos, esp_err_to_name(err));
    else ESP_LOGI("lingtts", "Read voice data from %s (%u bytes)", archive.url, (unsigned)archive.received);
    free(staging);
    free(input);
    free(window);
    free(inflater);
    if (client) esp_http_client_cleanup(client);
    return err;
}

static void download_voice(void *arg)
{
    unsigned voice = (uintptr_t)arg;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, 0) == pdTRUE) {
        if (!app_lingtts_voice()) {
            wifi_ps_type_t previous_ps;
            bool restore_ps = esp_wifi_get_ps(&previous_ps) == ESP_OK && previous_ps != WIFI_PS_NONE &&
                              esp_wifi_set_ps(WIFI_PS_NONE) == ESP_OK;
            mbedtls_sha256_context hash;
            mbedtls_sha256_init(&hash);
            size_t start = voice == 2 ? 1 : 0;
            err = mbedtls_sha256_starts(&hash, 0) == 0 ? esp_partition_erase_range(s_slot, 0, SLOT_SIZE) : ESP_FAIL;
            if (err == ESP_OK && voice == 2) err = download_archive(true, &s_voice_b_asset, 1, &hash);
            if (err == ESP_OK) {
                err = download_archive(false, s_sdk_assets + start,
                                       sizeof(s_sdk_assets) / sizeof(*s_sdk_assets) - start, &hash);
            }
            if (err == ESP_OK) err = commit_voice(voice, &hash);
            mbedtls_sha256_free(&hash);
            if (restore_ps) esp_wifi_set_ps(previous_ps);
        }
        xSemaphoreGive(s_lock);
    }
    atomic_store(&s_download_status, err);
    vTaskDelete(NULL);
}

esp_err_t app_lingtts_download(unsigned voice)
{
    if (voice < 1 || voice > 2) return ESP_ERR_INVALID_ARG;
    if (!s_lock || app_lingtts_voice()) return ESP_ERR_INVALID_STATE;
    int previous = atomic_load(&s_download_status);
    do {
        if (previous == ESP_ERR_NOT_FINISHED) return ESP_ERR_INVALID_STATE;
    } while (!atomic_compare_exchange_weak(&s_download_status, &previous, ESP_ERR_NOT_FINISHED));
    if (xTaskCreate(download_voice, "lingtts_get", 6144, (void *)(uintptr_t)voice, 2, NULL) != pdPASS) {
        atomic_store(&s_download_status, ESP_ERR_NO_MEM);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_lingtts_download_status(void)
{
    return atomic_load(&s_download_status);
}

esp_err_t app_lingtts_remove(void)
{
    if (!s_lock || xSemaphoreTake(s_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_partition_erase_range(s_slot, 0, MODEL_OFFSET);
    if (err == ESP_OK) {
        atomic_store(&s_voice, 0);
        err = esp_partition_erase_range(s_slot, MODEL_OFFSET, SLOT_SIZE - MODEL_OFFSET);
    }
    xSemaphoreGive(s_lock);
    return err;
}

typedef struct {
    FILE *file;
    size_t bytes;
    esp_err_t error;
} wav_output_t;

static int write_pcm(const int16_t *pcm, size_t samples, void *ctx)
{
    wav_output_t *out = ctx;
    size_t bytes = samples * sizeof(*pcm);
    if (bytes > LOCAL_AUDIO_MAX - out->bytes) out->error = ESP_ERR_INVALID_SIZE;
    else if (fwrite(pcm, 1, bytes, out->file) != bytes) out->error = ESP_ERR_NO_MEM;
    else out->bytes += bytes;
    return out->error != ESP_OK;
}

static esp_err_t write_wav(const char *path, lingtts_engine_t *engine, const char *text)
{
    struct {
        char riff[4]; uint32_t total; char wave_fmt[8]; uint32_t fmt_size;
        uint16_t pcm, channels; uint32_t hz, bytes_per_second;
        uint16_t block_align, bits; char data[4]; uint32_t size;
    } header = {"RIFF", 0, "WAVEfmt ", 16, 1, 1, 16000, 32000, 2, 16, "data", 0};
    _Static_assert(sizeof(header) == 44, "PCM WAV header");
    FILE *file = fopen(path, "wb");
    if (!file) return ESP_ERR_NO_MEM;
    wav_output_t out = { .file = file };
    esp_err_t err = ESP_ERR_NO_MEM;
    if (fwrite(&header, 1, sizeof(header), file) == sizeof(header)) {
        int speech = lingtts_engine_speak(engine, text, write_pcm, &out);
        err = out.error;
        if (err == ESP_OK && (speech != LINGTTS_OK || !out.bytes)) err = ESP_ERR_INVALID_RESPONSE;
        if (err == ESP_OK) {
            header.size = out.bytes;
            header.total = out.bytes + sizeof(header) - 8;
            if (fseek(file, 0, SEEK_SET) || fwrite(&header, 1, sizeof(header), file) != sizeof(header)) err = ESP_FAIL;
        }
    }
    if (fclose(file) && err == ESP_OK) err = ESP_FAIL;
    if (err != ESP_OK) unlink(path);
    return err;
}

esp_err_t app_lingtts_speak(const char *text, char **result)
{
    *result = NULL;
    if (!s_lock || xSemaphoreTake(s_lock, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    const void *assets;
    esp_partition_mmap_handle_t mapping;
    if (app_lingtts_voice()) {
        err = esp_partition_mmap(s_slot, 0, DICT_OFFSET + DICT_SIZE, ESP_PARTITION_MMAP_DATA, &assets, &mapping);
        if (err == ESP_OK) {
            lingtts_engine_cfg_t cfg;
            lingtts_engine_default_cfg(&cfg);
            cfg.model = (const uint8_t *)assets + MODEL_OFFSET;
            cfg.model_size = MODEL_SIZE;
            cfg.frontend = (const uint8_t *)assets + DICT_OFFSET;
            cfg.frontend_size = DICT_SIZE;
            cfg.mem = heap_caps_get_total_size(MALLOC_CAP_SPIRAM) ? LINGTTS_MEM_PSRAM : LINGTTS_MEM_INTERNAL;
            cfg.flags |= LINGTTS_ENGINE_NO_COPY;
            lingtts_engine_t *engine = NULL;
            int status = lingtts_engine_create(&engine, &cfg);
            if (status != LINGTTS_OK) err = status == LINGTTS_ERR_ARENA ? ESP_ERR_NO_MEM : ESP_ERR_INVALID_RESPONSE;
            else {
                char dir[128];
                char *path = NULL;
                err = claw_paths_join(CLAW_PATH_DATA, CLOUD_MEDIA_TTS_DIR, dir, sizeof(dir));
                if (err == ESP_OK && mkdir(dir, 0755) && errno != EEXIST) err = ESP_ERR_NO_MEM;
                if (err == ESP_OK && asprintf(&path, "%s/pending.wav", dir) < 0) err = ESP_ERR_NO_MEM;
                if (err == ESP_OK) err = write_wav(path, engine, text);
                if (err == ESP_OK) *result = path;
                else free(path);
                lingtts_engine_destroy(engine);
            }
            esp_partition_munmap(mapping);
        }
    }
    xSemaphoreGive(s_lock);
    return err;
}
