/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "http_server_priv.h"
#include "claw_image_cache.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
#include "esp_timer.h"
#endif

static const char *TAG = "http_files";
#define UPLOAD_STORE "/.esp-web-upload"
static const char UPLOAD_STORE_MARKER[] = "esp-claw-web-upload-v1";

typedef struct {
    char directory[HTTP_SERVER_PATH_MAX];
    char marker[HTTP_SERVER_PATH_MAX];
    char journal[HTTP_SERVER_PATH_MAX];
    char publishing[HTTP_SERVER_PATH_MAX];
    char staged[HTTP_SERVER_PATH_MAX];
    char backup[HTTP_SERVER_PATH_MAX];
} web_upload_paths_t;

static bool upload_store_path(const char *relative)
{
    while (*relative == '/' || (relative[0] == '.' && relative[1] == '/')) relative++;
    size_t length = strcspn(relative, "/");
    while (length && (relative[length - 1] == ' ' || relative[length - 1] == '.')) length--;
    return length == sizeof(UPLOAD_STORE) - 2 && strncasecmp(relative, UPLOAD_STORE + 1, length) == 0;
}

static web_upload_paths_t *web_upload_paths(void)
{
    web_upload_paths_t *paths = malloc(sizeof(*paths));
    if (!paths) {
        errno = ENOMEM;
        return NULL;
    }
    if (http_server_resolve_storage_path(UPLOAD_STORE, paths->directory, sizeof(paths->directory)) != ESP_OK ||
            http_server_resolve_storage_path(UPLOAD_STORE "/managed", paths->marker, sizeof(paths->marker)) != ESP_OK ||
            http_server_resolve_storage_path(UPLOAD_STORE "/target", paths->journal, sizeof(paths->journal)) != ESP_OK ||
            http_server_resolve_storage_path(UPLOAD_STORE "/publishing", paths->publishing, sizeof(paths->publishing)) != ESP_OK ||
            http_server_resolve_storage_path(UPLOAD_STORE "/pending", paths->staged, sizeof(paths->staged)) != ESP_OK ||
            http_server_resolve_storage_path(UPLOAD_STORE "/backup", paths->backup, sizeof(paths->backup)) != ESP_OK) {
        free(paths);
        errno = ENAMETOOLONG;
        return NULL;
    }
    return paths;
}

static int remove_upload_artifact(const char *path)
{
    return unlink(path) == 0 || errno == ENOENT ? 0 : -1;
}

static int upload_path_exists(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        if (S_ISREG(st.st_mode)) return 1;
        errno = EBUSY;
        return -1;
    }
    return errno == ENOENT ? 0 : -1;
}

static int finish_upload_file(FILE *file)
{
    int err = (fflush(file) == 0 && fsync(fileno(file)) == 0) ? 0 : errno;
    if (fclose(file) != 0 && !err) err = errno;
    if (!err) return 0;
    errno = err;
    return -1;
}

static int save_upload_record(const char *path, const char *value)
{
    FILE *file = fopen(path, "wb");
    if (!file) return -1;
    size_t length = strlen(value) + 1;
    if (fwrite(value, 1, length, file) == length) return finish_upload_file(file);
    int err = errno;
    fclose(file);
    errno = err;
    return -1;
}

static bool read_upload_record(const char *path, char *value, size_t size)
{
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    size_t length = fread(value, 1, size, file);
    bool valid = length > 1 && !value[length - 1] && strnlen(value, length) == length - 1 && fgetc(file) == EOF;
    fclose(file);
    return valid;
}

static int web_upload_store_managed(const web_upload_paths_t *paths)
{
    FILE *marker = fopen(paths->marker, "rb");
    if (!marker) return errno == ENOENT ? 0 : -1;
    char value[sizeof(UPLOAD_STORE_MARKER)];
    size_t length = fread(value, 1, sizeof(value), marker);
    bool prefix = memcmp(value, UPLOAD_STORE_MARKER, length) == 0;
    bool truncated = length < sizeof(value) && prefix && feof(marker) && !ferror(marker);
    bool match = length == sizeof(value) && prefix && fgetc(marker) == EOF && !ferror(marker);
    fclose(marker);
    if (match) return 1;
    errno = truncated ? EINPROGRESS : EBUSY;
    return -1;
}

static bool upload_directory_has_only(const char *path, const char *allowed)
{
    DIR *dir = opendir(path);
    if (!dir) return false;
    errno = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
            (allowed && !strcasecmp(entry->d_name, allowed)))) {}
    bool clear = !entry && errno == 0;
    closedir(dir);
    return clear;
}

/* The journal names the only target eligible for restoring a saved file after
 * reboot. All other recovery operations are on names owned by this store. */
static int recover_web_upload(const web_upload_paths_t *paths)
{
    int managed = web_upload_store_managed(paths);
    if (managed <= 0) return managed;
    int backup = upload_path_exists(paths->backup);
    int staged = upload_path_exists(paths->staged);
    int publishing = upload_path_exists(paths->publishing);
    if (backup < 0 || staged < 0 || publishing < 0) return -1;
    if (backup || (publishing && staged)) {
        char relative[HTTP_SERVER_PATH_MAX];
        char target[HTTP_SERVER_PATH_MAX];
        if (!read_upload_record(paths->journal, relative, sizeof(relative)) ||
                upload_store_path(relative) ||
                http_server_resolve_storage_path(relative, target, sizeof(target)) != ESP_OK) {
            errno = EBUSY;
            return -1;
        }
        int exists = upload_path_exists(target);
        if (exists < 0) return -1;
        char phase[12];
        bool phase_known = publishing && read_upload_record(paths->publishing, phase, sizeof(phase));
        bool may_be_restoring = publishing && (!phase_known || strcmp(phase, "rename") != 0);
        bool restored = !backup && phase_known && strcmp(phase, "restore") == 0;
        if (exists && !restored && (staged || may_be_restoring)) {
            /* A torn FATFS rename can leave two entries sharing one data
             * chain. Unlinking either entry could damage the other. */
            errno = EBUSY;
            return -1;
        }
        if (backup) {
            if (!exists && (save_upload_record(paths->publishing, "restore") != 0 ||
                            rename(paths->backup, target) != 0)) return -1;
            if (exists && remove_upload_artifact(paths->backup) != 0) return -1;
        }
    }
    if (remove_upload_artifact(paths->staged) != 0) return -1;
    if (remove_upload_artifact(paths->publishing) != 0) return -1;
    return remove_upload_artifact(paths->journal);
}

static int recover_pending_web_upload(void)
{
    char journal[HTTP_SERVER_PATH_MAX];
    if (http_server_resolve_storage_path(UPLOAD_STORE "/target", journal, sizeof(journal)) != ESP_OK) return -1;
    int pending = upload_path_exists(journal);
    if (pending == 0 &&
            http_server_resolve_storage_path(UPLOAD_STORE "/backup", journal, sizeof(journal)) == ESP_OK) {
        pending = upload_path_exists(journal);
    }
    if (pending <= 0) return pending;
    web_upload_paths_t *paths = web_upload_paths();
    if (!paths) return -1;
    int err = recover_web_upload(paths);
    free(paths);
    if (err != 0) ESP_LOGW(TAG, "Upload recovery needs attention at " UPLOAD_STORE);
    return err;
}

/* Keep one directory open and bound stack usage even for deeply nested imports. */
static int rmdir_recursive(char *path, const char *last_entry)
{
    size_t root_length = strlen(path);
    for (;;) {
        DIR *dir = opendir(path);
        if (!dir) return -1;
        size_t parent_length = strlen(path);
        bool is_root = parent_length == root_length;
        struct dirent *entry;
        while ((entry = readdir(dir)) && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
                (is_root && last_entry && !strcmp(entry->d_name, last_entry)))) {}
        if (!entry) {
            closedir(dir);
            if (is_root && last_entry) {
                int length = snprintf(path + root_length, HTTP_SERVER_PATH_MAX - root_length, "/%s", last_entry);
                if (length < 0 || (size_t)length >= HTTP_SERVER_PATH_MAX - root_length) {
                    errno = ENAMETOOLONG;
                    return -1;
                }
                if (unlink(path) != 0 && errno != ENOENT) return -1;
                path[root_length] = '\0';
            }
            if (rmdir(path) != 0) return -1;
            if (is_root) return 0;
            *strrchr(path, '/') = '\0';
            continue;
        }
        int length = snprintf(path + parent_length, HTTP_SERVER_PATH_MAX - parent_length, "/%s", entry->d_name);
        closedir(dir);
        if (length < 0 || (size_t)length >= HTTP_SERVER_PATH_MAX - parent_length) {
            errno = ENAMETOOLONG;
            return -1;
        }
        struct stat st;
        if (stat(path, &st) != 0) return -1;
        if (S_ISDIR(st.st_mode)) continue;
        if (unlink(path) != 0) return -1;
        path[parent_length] = '\0';
    }
}

#if CONFIG_APP_CLAW_CAP_SKILL_MGR
#define SKILL_IMPORT_LEASES 8
#define SKILL_IMPORT_IDLE_US (10LL * 60 * 1000000)
#define SKILL_IMPORT_CHECK_US (60ULL * 1000000)
#define SKILL_IMPORT_MARKER ".esp-skill-import"
#define SKILL_IMPORT_PUBLISHING ".esp-skill-installing"

typedef struct {
    char id[HTTP_SKILL_IMPORT_ID_LEN + 1];
    int64_t touched_us;
} skill_import_lease_t;

/* Lease edits and tree removal run on the HTTP task after startup. */
static skill_import_lease_t s_imports[SKILL_IMPORT_LEASES];
static esp_timer_handle_t s_import_timer;
static httpd_handle_t s_import_server;
static StaticSemaphore_t s_import_timer_lock_storage;
static SemaphoreHandle_t s_import_timer_lock;

static bool skill_import_id(const char *relative, char *id, bool *is_root)
{
    const size_t prefix_len = sizeof(HTTP_SKILL_IMPORT_PREFIX) - 1;
    if (strncmp(relative, HTTP_SKILL_IMPORT_PREFIX, prefix_len) != 0) return false;
    const char *start = relative + prefix_len;
    if (strspn(start, "0123456789abcdef") != HTTP_SKILL_IMPORT_ID_LEN ||
            (start[HTTP_SKILL_IMPORT_ID_LEN] && start[HTTP_SKILL_IMPORT_ID_LEN] != '/')) return false;
    memcpy(id, start, HTTP_SKILL_IMPORT_ID_LEN);
    id[HTTP_SKILL_IMPORT_ID_LEN] = '\0';
    *is_root = start[HTTP_SKILL_IMPORT_ID_LEN] == '\0';
    return true;
}

static bool skill_import_internal_path(const char *relative)
{
    const char *leaf = relative + sizeof(HTTP_SKILL_IMPORT_PREFIX) + HTTP_SKILL_IMPORT_ID_LEN - 1;
    return strcasecmp(leaf, "/" SKILL_IMPORT_MARKER) == 0 ||
           strcasecmp(leaf, "/" SKILL_IMPORT_PUBLISHING) == 0;
}

static skill_import_lease_t *find_skill_import(const char *id)
{
    for (size_t i = 0; i < SKILL_IMPORT_LEASES; ++i) {
        if (strcmp(s_imports[i].id, id) == 0) return &s_imports[i];
    }
    return NULL;
}

bool http_server_skill_import_touch(const char *upload_id)
{
    skill_import_lease_t *lease = find_skill_import(upload_id);
    if (!lease) return false;
    lease->touched_us = esp_timer_get_time();
    return true;
}

static bool skill_import_marker(const char *directory, bool create)
{
    char marker[HTTP_SERVER_PATH_MAX];
    int length = snprintf(marker, sizeof(marker), "%s/" SKILL_IMPORT_MARKER, directory);
    if (length < 0 || (size_t)length >= sizeof(marker)) {
        errno = ENAMETOOLONG;
        return false;
    }
    if (!create) {
        struct stat st;
        return stat(marker, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0;
    }
    /* The marker is published before accepting any files into this staging directory. */
    int fd = open(marker, O_WRONLY | O_CREAT | O_EXCL, 0600);
    return fd >= 0 && close(fd) == 0;
}

static esp_err_t start_skill_import(const char *id, const char *path)
{
    if (find_skill_import(id)) return ESP_ERR_INVALID_STATE;
    skill_import_lease_t *lease = find_skill_import("");
    if (!lease) return ESP_ERR_NO_MEM;
    if (mkdir(path, 0775) != 0) return errno == EEXIST ? ESP_ERR_INVALID_STATE : ESP_FAIL;
    if (!skill_import_marker(path, true)) {
        int err = errno;
        (void)rmdir(path);
        errno = err;
        return ESP_FAIL;
    }
    strlcpy(lease->id, id, sizeof(lease->id));
    lease->touched_us = esp_timer_get_time();
    return ESP_OK;
}

static bool remove_skill_import(const char *id)
{
    char relative[sizeof(HTTP_SKILL_IMPORT_PREFIX) + HTTP_SKILL_IMPORT_ID_LEN];
    char path[HTTP_SERVER_PATH_MAX];
    snprintf(relative, sizeof(relative), HTTP_SKILL_IMPORT_PREFIX "%s", id);
    if (http_server_resolve_storage_path(relative, path, sizeof(path)) != ESP_OK) return false;
    struct stat st;
    if (stat(path, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode) || !skill_import_marker(path, false)) return false;
    char record[HTTP_SERVER_PATH_MAX];
    int length = snprintf(record, sizeof(record), "%s/" SKILL_IMPORT_PUBLISHING, path);
    if (length < 0 || (size_t)length >= sizeof(record)) return false;
    int installing = upload_path_exists(record);
    if (installing < 0) return false;
    if (installing) {
        char name[HTTP_SERVER_PATH_MAX];
        if (!read_upload_record(record, name, sizeof(name)) || strpbrk(name, "/\\") || strstr(name, "..")) return false;
        size_t base = strlen(path);
        length = snprintf(path + base, sizeof(path) - base, "/%s", name);
        if (length < 0 || (size_t)length >= sizeof(path) - base) return false;
        if (stat(path, &st) == 0) {
            length = snprintf(record, sizeof(record), "/skills/%s", name);
            if (length < 0 || (size_t)length >= sizeof(record) ||
                    http_server_resolve_storage_path(record, path, sizeof(path)) != ESP_OK ||
                    stat(path, &st) == 0 || errno != ENOENT) return false;
            if (http_server_resolve_storage_path(relative, path, sizeof(path)) != ESP_OK) return false;
        } else {
            if (errno != ENOENT) return false;
            path[base] = '\0';
        }
    }
    return rmdir_recursive(path, SKILL_IMPORT_MARKER) == 0;
}

bool http_server_skill_import_installing(const char *staging, const char *skill_id)
{
    char record[HTTP_SERVER_PATH_MAX];
    int length = snprintf(record, sizeof(record), "%s/" SKILL_IMPORT_PUBLISHING, staging);
    return length >= 0 && (size_t)length < sizeof(record) && save_upload_record(record, skill_id) == 0;
}

void http_server_skill_import_done(const char *upload_id)
{
    skill_import_lease_t *lease = find_skill_import(upload_id);
    if (lease && remove_skill_import(upload_id)) lease->id[0] = '\0';
}

static void cleanup_skill_imports(void *arg)
{
    (void)arg;
    int64_t now = esp_timer_get_time();
    for (size_t i = 0; i < SKILL_IMPORT_LEASES; ++i) {
        skill_import_lease_t *lease = &s_imports[i];
        if (lease->id[0] && now - lease->touched_us >= SKILL_IMPORT_IDLE_US &&
                remove_skill_import(lease->id)) lease->id[0] = '\0';
    }
}

static void queue_skill_import_cleanup(void *arg)
{
    (void)arg;
    if (xSemaphoreTake(s_import_timer_lock, 0) != pdTRUE) return;
    if (s_import_server) httpd_queue_work(s_import_server, cleanup_skill_imports, NULL);
    xSemaphoreGive(s_import_timer_lock);
}

static void start_skill_import_cleanup(httpd_handle_t server)
{
    /* No Web import survives a restart. Preserve directories without the
     * ownership marker, including imports from older firmware. */
    memset(s_imports, 0, sizeof(s_imports));
    DIR *base = opendir(http_server_ctx()->storage_base_path);
    if (base) {
        struct dirent *entry;
        while ((entry = readdir(base))) {
            char relative[sizeof(HTTP_SKILL_IMPORT_PREFIX) + HTTP_SKILL_IMPORT_ID_LEN];
            char id[HTTP_SKILL_IMPORT_ID_LEN + 1];
            bool is_root;
            if (strlen(entry->d_name) == sizeof(relative) - 2) {
                relative[0] = '/';
                memcpy(relative + 1, entry->d_name, sizeof(relative) - 1);
                if (skill_import_id(relative, id, &is_root) && is_root) (void)remove_skill_import(id);
            }
        }
        closedir(base);
    }

    if (!s_import_timer_lock) s_import_timer_lock = xSemaphoreCreateMutexStatic(&s_import_timer_lock_storage);
    const esp_timer_create_args_t args = {
        .callback = queue_skill_import_cleanup,
        .name = "skill_import_gc",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_import_timer) == ESP_OK) {
        xSemaphoreTake(s_import_timer_lock, portMAX_DELAY);
        s_import_server = server;
        xSemaphoreGive(s_import_timer_lock);
        if (esp_timer_start_periodic(s_import_timer, SKILL_IMPORT_CHECK_US) == ESP_OK) return;
        http_server_stop_skill_import_cleanup();
    }
    ESP_LOGW(TAG, "Could not schedule stale skill import cleanup");
}

void http_server_stop_skill_import_cleanup(void)
{
    if (!s_import_timer) return;
    esp_timer_stop(s_import_timer);
    xSemaphoreTake(s_import_timer_lock, portMAX_DELAY);
    s_import_server = NULL;
    xSemaphoreGive(s_import_timer_lock);
    esp_timer_delete(s_import_timer);
    s_import_timer = NULL;
}

static esp_err_t expired_import(httpd_req_t *req)
{
    httpd_resp_set_status(req, "410 Gone");
    return httpd_resp_sendstr(req, "skill_upload_expired");
}
#endif

static int mkdir_parents(char *path, mode_t mode)
{
    if (!path || path[0] != '/') {
        return -1;
    }
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') {
            continue;
        }
        *p = '\0';
        if (mkdir(path, mode) != 0 && errno != EEXIST) {
            *p = '/';
            return -1;
        }
        *p = '/';
    }
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static esp_err_t files_list_handler(httpd_req_t *req)
{
    recover_pending_web_upload();
    char relative_path[HTTP_SERVER_PATH_MAX] = "/";
    if (http_server_query_get(req, "path", relative_path, sizeof(relative_path)) != ESP_OK) {
        strlcpy(relative_path, "/", sizeof(relative_path));
    }

    char full_path[HTTP_SERVER_PATH_MAX];
    if (http_server_resolve_storage_path(relative_path, full_path, sizeof(full_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }

    DIR *dir = opendir(full_path);
    if (!dir) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Directory not found");
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *entries = cJSON_CreateArray();
    if (!root || !entries) {
        closedir(dir);
        cJSON_Delete(root);
        cJSON_Delete(entries);
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    http_server_json_add_string(root, "path", relative_path);
    cJSON_AddItemToObject(root, "entries", entries);

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char child_relative[HTTP_SERVER_PATH_MAX];
        char child_full[HTTP_SERVER_PATH_MAX];
        if (!http_server_build_child_relative_path(relative_path, entry->d_name, child_relative, sizeof(child_relative)) ||
            http_server_resolve_storage_path(child_relative, child_full, sizeof(child_full)) != ESP_OK) {
            continue;
        }

        struct stat st = {0};
        if (stat(child_full, &st) != 0) {
            continue;
        }

        cJSON *item = cJSON_CreateObject();
        if (!item) {
            continue;
        }

        http_server_json_add_string(item, "name", entry->d_name);
        http_server_json_add_string(item, "path", child_relative);
        cJSON_AddBoolToObject(item, "is_dir", S_ISDIR(st.st_mode));
        cJSON_AddNumberToObject(item, "size", (double)st.st_size);
        cJSON_AddItemToArray(entries, item);
    }

    closedir(dir);
    return http_server_send_json_response(req, root);
}

static esp_err_t file_download_handler(httpd_req_t *req)
{
    recover_pending_web_upload();
    const char *relative_path = req->uri + strlen("/files");
    if (!http_server_path_is_safe(relative_path)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }

    char full_path[HTTP_SERVER_PATH_MAX];
    if (http_server_resolve_storage_path(relative_path, full_path, sizeof(full_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }

    struct stat st = {0};
    if (stat(full_path, &st) != 0 || S_ISDIR(st.st_mode)) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    }

    FILE *file = fopen(full_path, "rb");
    if (!file) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to open file");
    }

    char *scratch = http_server_alloc_scratch_buffer();
    if (!scratch) {
        fclose(file);
        httpd_resp_send_500(req);
        return ESP_ERR_NO_MEM;
    }

    const char *type = "application/octet-stream";
    if (strncmp(relative_path, "/tts/voice-", sizeof("/tts/voice-") - 1) == 0) {
        const char *extension = strrchr(relative_path, '.');
        if (extension && strcmp(extension, ".mp3") == 0) type = "audio/mpeg";
        else if (extension && strcmp(extension, ".wav") == 0) type = "audio/wav";
    }
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    while (!feof(file)) {
        size_t read_bytes = fread(scratch, 1, HTTP_SERVER_SCRATCH_SIZE, file);
        if (read_bytes == 0) {
            /* fread returned 0: either clean EOF or a hard read error, which
             * also leaves feof() false and would otherwise spin forever and pin
             * this worker plus its scratch buffer. On a genuine read error,
             * leave the chunked stream unterminated and return ESP_FAIL so the
             * server aborts the connection: the client then sees a broken
             * transfer instead of a cleanly finished but silently truncated
             * file. (Headers may already be on the wire; aborting is still the
             * most honest signal we can give.) Clean EOF just ends the loop. */
            if (ferror(file)) {
                free(scratch);
                fclose(file);
                return ESP_FAIL;
            }
            break;
        }
        if (httpd_resp_send_chunk(req, scratch, read_bytes) != ESP_OK) {
            free(scratch);
            fclose(file);
            return ESP_FAIL;
        }
    }

    free(scratch);
    fclose(file);
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t files_upload_write_error(httpd_req_t *req, int write_errno)
{
    if (write_errno == ENOSPC) {
        httpd_resp_set_status(req, "507 Insufficient Storage");
        return httpd_resp_sendstr(req, "Device storage is full");
    }
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload failed");
}

static esp_err_t upload_conflict(httpd_req_t *req, const char *message)
{
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, message);
}

static FILE *open_web_upload(const web_upload_paths_t *paths, const char *relative)
{
    int managed = web_upload_store_managed(paths);
    if (managed < 0 && errno == EINPROGRESS) {
        /* A first-time power cut can leave only a partial ownership marker.
         * With any other files present, preserve them for inspection. */
        if (!upload_directory_has_only(paths->directory, "managed")) {
            errno = EBUSY;
            return NULL;
        }
        if (unlink(paths->marker) != 0) return NULL;
        managed = 0;
    }
    if (managed < 0) return NULL;
    if (!managed) {
        if (mkdir(paths->directory, 0755) != 0) {
            if (errno != EEXIST) return NULL;
            if (!upload_directory_has_only(paths->directory, NULL)) {
                errno = EBUSY;
                return NULL;
            }
        }
        int fd = open(paths->marker, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return NULL;
        FILE *marker = fdopen(fd, "wb");
        if (!marker) {
            int err = errno;
            close(fd);
            unlink(paths->marker);
            errno = err;
            return NULL;
        }
        bool written = fwrite(UPLOAD_STORE_MARKER, 1, sizeof(UPLOAD_STORE_MARKER), marker) == sizeof(UPLOAD_STORE_MARKER);
        if (finish_upload_file(marker) != 0 || !written) {
            int err = errno;
            unlink(paths->marker);
            errno = err;
            return NULL;
        }
    }
    if (recover_web_upload(paths) != 0) return NULL;
    if (save_upload_record(paths->journal, relative) != 0) return NULL;
    return fopen(paths->staged, "wb");
}

static int publish_upload(const web_upload_paths_t *paths, const char *target, bool replace)
{
    struct stat st;
    if (stat(target, &st) == 0) {
        if (!replace || !S_ISREG(st.st_mode)) {
            errno = EEXIST;
            return -1;
        }
        // FATFS rename refuses an existing destination.
        if (rename(target, paths->backup) != 0) return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    if (save_upload_record(paths->publishing, "rename") != 0) return -1;
    return rename(paths->staged, target);
}

static esp_err_t files_upload_handler(httpd_req_t *req)
{
    if (recover_pending_web_upload() != 0) return upload_conflict(req, "upload_backup_exists");
    char relative_path[HTTP_SERVER_PATH_MAX] = {0};
    if (http_server_query_get(req, "path", relative_path, sizeof(relative_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    if (upload_store_path(relative_path)) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Reserved upload path");
    if (req->content_len > HTTP_SERVER_UPLOAD_MAX_SIZE) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid upload size");
    }

    char full_path[HTTP_SERVER_PATH_MAX];
    if (http_server_resolve_storage_path(relative_path, full_path, sizeof(full_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    char import_id[HTTP_SKILL_IMPORT_ID_LEN + 1];
    bool import_root;
    bool is_import = skill_import_id(relative_path, import_id, &import_root);
    if (is_import && (import_root || !http_server_skill_import_touch(import_id))) return expired_import(req);
    if (is_import && skill_import_internal_path(relative_path)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Reserved skill path");
    }
#endif

    claw_image_cache_writer_t image = {0};
    bool cached = claw_image_cache_manages(full_path);
    char replace_value[2];
    bool replace = http_server_query_get(req, "replace", replace_value, sizeof(replace_value)) == ESP_OK &&
                   strcmp(replace_value, "1") == 0;
    struct stat existing;
    if (stat(full_path, &existing) == 0) {
        if (cached || !S_ISREG(existing.st_mode)) return upload_conflict(req, "file_not_replaceable");
        if (!replace) return upload_conflict(req, "file_exists");
    } else if (errno != ENOENT) {
        return files_upload_write_error(req, errno);
    }
    FILE *file = NULL;
    web_upload_paths_t *paths = NULL;
    if (cached) {
        if (!req->content_len) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid upload size");
        }
        if (claw_image_cache_begin(&image, full_path, req->content_len, HTTP_SERVER_UPLOAD_MAX_SIZE) != ESP_OK) {
            return files_upload_write_error(req, errno);
        }
    } else {
        char parent_path[HTTP_SERVER_PATH_MAX];
        strlcpy(parent_path, full_path, sizeof(parent_path));
        char *slash = strrchr(parent_path, '/');
        if (!slash || slash == parent_path) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        }
        *slash = '\0';
        struct stat st;
        if (stat(parent_path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Parent directory not found");
        }
        paths = web_upload_paths();
        file = paths ? open_web_upload(paths, relative_path) : NULL;
        if (!file) {
            int err = errno;
            if (paths) {
                (void)recover_web_upload(paths);
                free(paths);
            }
            if (err == EBUSY) return upload_conflict(req, "upload_backup_exists");
            return files_upload_write_error(req, err);
        }
    }

    char *scratch = req->content_len ? http_server_alloc_scratch_buffer() : NULL;
    int remaining = req->content_len;
    int write_errno = 0;
    while (scratch && remaining > 0) {
        int chunk = remaining > HTTP_SERVER_SCRATCH_SIZE ? HTTP_SERVER_SCRATCH_SIZE : remaining;
        int received = httpd_req_recv(req, scratch, chunk);
        errno = 0;
        if (received <= 0 || (cached ? claw_image_cache_write(&image, scratch, received) != ESP_OK
                                     : fwrite(scratch, 1, received, file) != (size_t)received)) {
            write_errno = errno;
            break;
        }
        remaining -= received;
    }
    free(scratch);
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    if (is_import) (void)http_server_skill_import_touch(import_id);
#endif
    bool complete = remaining == 0;
    if (cached) {
        if (claw_image_cache_finish(&image, complete) != ESP_OK) {
            complete = false;
            write_errno = errno;
        }
    } else {
        int close_status = complete ? finish_upload_file(file) : fclose(file);
        if (close_status != 0) {
            complete = false;
            write_errno = errno;
        }
        if (complete && publish_upload(paths, full_path, replace) != 0) {
            complete = false;
            write_errno = errno;
        }
        if (recover_web_upload(paths) != 0) ESP_LOGW(TAG, "Could not finish upload recovery");
        free(paths);
    }
    if (!complete) {
        if (write_errno == EEXIST) return upload_conflict(req, "file_exists");
        if (write_errno == EBUSY) return upload_conflict(req, "upload_backup_exists");
        return files_upload_write_error(req, write_errno);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t files_delete_handler(httpd_req_t *req)
{
    if (recover_pending_web_upload() != 0) return upload_conflict(req, "upload_backup_exists");
    char relative_path[HTTP_SERVER_PATH_MAX] = {0};
    if (http_server_query_get(req, "path", relative_path, sizeof(relative_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing path");
    }
    if (upload_store_path(relative_path) || strspn(relative_path, "/.") == strlen(relative_path)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Protected directory");
    }

    char recursive_str[8] = {0};
    http_server_query_get(req, "recursive", recursive_str, sizeof(recursive_str));
    bool recursive = (strcmp(recursive_str, "1") == 0 || strcmp(recursive_str, "true") == 0);

    char full_path[HTTP_SERVER_PATH_MAX];
    if (http_server_resolve_storage_path(relative_path, full_path, sizeof(full_path)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    char import_id[HTTP_SKILL_IMPORT_ID_LEN + 1];
    bool import_root;
    if (skill_import_id(relative_path, import_id, &import_root)) {
        char staging[sizeof(HTTP_SKILL_IMPORT_PREFIX) + HTTP_SKILL_IMPORT_ID_LEN];
        char staging_path[HTTP_SERVER_PATH_MAX];
        snprintf(staging, sizeof(staging), HTTP_SKILL_IMPORT_PREFIX "%s", import_id);
        if (http_server_resolve_storage_path(staging, staging_path, sizeof(staging_path)) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
        }
        if (skill_import_marker(staging_path, false)) {
            if (!import_root || !recursive || !remove_skill_import(import_id)) {
                return upload_conflict(req, "skill_upload_recovery_required");
            }
            http_server_skill_import_done(import_id);
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_sendstr(req, "{\"ok\":true}");
        }
    }
#endif

    struct stat st = {0};
    if (stat(full_path, &st) != 0) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Path not found");
    }

    if (S_ISDIR(st.st_mode)) {
        if (recursive) {
            if (rmdir_recursive(full_path, NULL) != 0) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Recursive delete failed");
            }
        } else {
            DIR *check_dir = opendir(full_path);
            if (check_dir) {
                bool has_children = false;
                struct dirent *de;
                while ((de = readdir(check_dir)) != NULL) {
                    if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
                        has_children = true;
                        break;
                    }
                }
                closedir(check_dir);
                if (has_children) {
                    httpd_resp_set_type(req, "application/json");
                    httpd_resp_set_status(req, "409 Conflict");
                    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
                    return httpd_resp_sendstr(req, "{\"error\":\"directory_not_empty\",\"message\":\"Directory is not empty. Use recursive delete to remove all contents.\"}");
                }
            }
            if (rmdir(full_path) != 0) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Delete failed");
            }
        }
    } else {
        if (unlink(full_path) != 0) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Delete failed");
        }
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t files_mkdir_handler(httpd_req_t *req)
{
    cJSON *root = NULL;
    if (http_server_parse_json_body(req, &root) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON body");
    }

    cJSON *path_item = cJSON_GetObjectItemCaseSensitive(root, "path");
    if (!cJSON_IsString(path_item) || !http_server_path_is_safe(path_item->valuestring) ||
            upload_store_path(path_item->valuestring)) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }

    cJSON *rec_item = cJSON_GetObjectItemCaseSensitive(root, "recursive");
    const bool mk_recursive = cJSON_IsBool(rec_item) && cJSON_IsTrue(rec_item);

    char full_path[HTTP_SERVER_PATH_MAX];
    esp_err_t err = http_server_resolve_storage_path(path_item->valuestring, full_path, sizeof(full_path));
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    char import_id[HTTP_SKILL_IMPORT_ID_LEN + 1];
    bool import_root;
    bool is_import = skill_import_id(path_item->valuestring, import_id, &import_root);
    if (is_import && skill_import_internal_path(path_item->valuestring)) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Reserved skill path");
    }
#endif
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    if (is_import && import_root) {
        err = start_skill_import(import_id, full_path);
        if (err == ESP_ERR_NO_MEM) {
            httpd_resp_set_status(req, "503 Service Unavailable");
            return httpd_resp_sendstr(req, "skill_upload_busy");
        }
        if (err == ESP_ERR_INVALID_STATE) return upload_conflict(req, "file_exists");
        if (err != ESP_OK) return files_upload_write_error(req, errno);
    } else if (is_import && !http_server_skill_import_touch(import_id)) {
        return expired_import(req);
    } else
#endif

    if (mk_recursive) {
        char mkdir_buf[HTTP_SERVER_PATH_MAX];
        strlcpy(mkdir_buf, full_path, sizeof(mkdir_buf));
        if (mkdir_parents(mkdir_buf, 0775) != 0) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create directory");
        }
    } else if (mkdir(full_path, 0775) != 0 && errno != EEXIST) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to create directory");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t http_server_register_files_routes(httpd_handle_t server)
{
    recover_pending_web_upload();
#if CONFIG_APP_CLAW_CAP_SKILL_MGR
    start_skill_import_cleanup(server);
#endif
    const httpd_uri_t handlers[] = {
        { .uri = "/api/files", .method = HTTP_GET, .handler = files_list_handler },
        { .uri = "/api/files", .method = HTTP_DELETE, .handler = files_delete_handler },
        { .uri = "/api/files/upload", .method = HTTP_POST, .handler = files_upload_handler },
        { .uri = "/api/files/mkdir", .method = HTTP_POST, .handler = files_mkdir_handler },
        { .uri = "/files/*", .method = HTTP_GET, .handler = file_download_handler },
    };

    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        esp_err_t err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            return err;
        }
    }
    return ESP_OK;
}
