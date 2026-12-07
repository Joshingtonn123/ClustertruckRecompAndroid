// Clustertruck's JNI bridge to the pinned Peanuts Native libnximport API.
// The upstream importer is built as libnximport.so; this small wrapper owns only the Clustertruck folder layout.
#define _FILE_OFFSET_BITS 64
#include <jni.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "nximport.h"

#define MAX_INPUTS 32
#define MAX_ENTRIES 300000
#define MAX_PATH_TEXT 4096
#define COPY_CHUNK (1u << 20)

static _Thread_local char g_wrapper_error[1024];

static void clear_error(void) { g_wrapper_error[0] = 0; }

static void set_error(const char *message) {
    if (!message) message = "Unknown NSP/XCI import error.";
    snprintf(g_wrapper_error, sizeof(g_wrapper_error), "%s", message);
}

static const char *current_error(void) {
    const char *native_error = nximport_last_error();
    return g_wrapper_error[0] ? g_wrapper_error :
           (native_error && *native_error ? native_error : "The Switch package importer failed.");
}

static char **read_paths(JNIEnv *env, jobjectArray array, int *count) {
    *count = array ? (*env)->GetArrayLength(env, array) : 0;
    if (*count < 1 || *count > MAX_INPUTS) {
        set_error("Select between 1 and 32 NSP/XCI files.");
        return NULL;
    }
    char **paths = calloc((size_t)*count, sizeof(*paths));
    if (!paths) {
        set_error("Not enough memory to prepare the selected package files.");
        return NULL;
    }
    for (int i = 0; i < *count; i++) {
        jstring item = (jstring)(*env)->GetObjectArrayElement(env, array, i);
        const char *value = item ? (*env)->GetStringUTFChars(env, item, NULL) : NULL;
        if (!value || !*value) {
            if (item) (*env)->DeleteLocalRef(env, item);
            for (int k = 0; k < i; k++) free(paths[k]);
            free(paths);
            set_error("One of the selected NSP/XCI files could not be opened.");
            return NULL;
        }
        paths[i] = strdup(value);
        (*env)->ReleaseStringUTFChars(env, item, value);
        (*env)->DeleteLocalRef(env, item);
        if (!paths[i]) {
            for (int k = 0; k < i; k++) free(paths[k]);
            free(paths);
            set_error("Not enough memory to prepare the selected package files.");
            return NULL;
        }
    }
    return paths;
}

static void free_paths(char **paths, int count) {
    if (!paths) return;
    for (int i = 0; i < count; i++) free(paths[i]);
    free(paths);
}

static int choose_base_title(char **paths, int count, char base_title[17],
                             unsigned long long *estimated_bytes) {
    base_title[0] = 0;
    *estimated_bytes = 0;
    for (int f = 0; f < count; f++) {
        NxImportInfo info[64];
        int found = 0;
        if (nximport_probe(paths[f], info, 64, &found) != 0) return -1;
        for (int i = 0; i < found && i < 64; i++) {
            if (info[i].kind != 0) continue;
            const char *id = info[i].title_id[0] ? info[i].title_id : info[i].app_id;
            if (!id || !*id) continue;
            if (!base_title[0]) {
                snprintf(base_title, 17, "%s", id);
            } else if (strcmp(base_title, id) != 0) {
                set_error("The selected files contain more than one base game. Select only Clustertruck and its update files.");
                return -1;
            }
        }
    }
    if (!base_title[0]) {
        set_error("No base game was found. Select the base Clustertruck XCI/NSP as well as any update NSP files.");
        return -1;
    }

    for (int f = 0; f < count; f++) {
        NxImportInfo info[64];
        int found = 0;
        if (nximport_probe(paths[f], info, 64, &found) != 0) return -1;
        for (int i = 0; i < found && i < 64; i++) {
            const char *app = info[i].app_id[0] ? info[i].app_id : info[i].title_id;
            if (strcmp(app, base_title) != 0) continue;
            if (ULLONG_MAX - *estimated_bytes < info[i].size) {
                set_error("The selected package size is too large to estimate safely.");
                return -1;
            }
            *estimated_bytes += info[i].size;
        }
    }
    return *estimated_bytes ? 0 : -1;
}

JNIEXPORT jint JNICALL
Java_com_lasrecomp_SwitchPackageImporter_loadKeys(JNIEnv *env, jclass cls, jstring path) {
    (void)cls;
    clear_error();
    const char *p = path ? (*env)->GetStringUTFChars(env, path, NULL) : NULL;
    int rc = p ? nximport_keys(p) : -1;
    if (path && p) (*env)->ReleaseStringUTFChars(env, path, p);
    if (rc != 0 && !nximport_last_error()[0]) set_error("Could not load the selected prod.keys file.");
    return rc;
}

JNIEXPORT jlong JNICALL
Java_com_lasrecomp_SwitchPackageImporter_estimateBytes(JNIEnv *env, jclass cls, jobjectArray array) {
    (void)cls;
    clear_error();
    int count = 0;
    char **paths = read_paths(env, array, &count);
    if (!paths) return -1;
    char base[17];
    unsigned long long bytes = 0;
    int rc = choose_base_title(paths, count, base, &bytes);
    free_paths(paths, count);
    return rc == 0 ? (jlong)bytes : -1;
}

typedef struct {
    JNIEnv *env;
    jobject callback;
    jmethodID on;
} Progress;

static void report_progress(Progress *p, const char *step, unsigned long long done, unsigned long long total) {
    if (!p || !p->callback || !p->on) return;
    jstring name = (*p->env)->NewStringUTF(p->env, step ? step : "Importing...");
    if (name) {
        (*p->env)->CallVoidMethod(p->env, p->callback, p->on, name, (jlong)done, (jlong)total);
        (*p->env)->DeleteLocalRef(p->env, name);
    }
    if ((*p->env)->ExceptionCheck(p->env)) (*p->env)->ExceptionClear(p->env);
}

static void writer_progress(void *user, const char *step, long long done, long long total) {
    report_progress((Progress *)user, step, done < 0 ? 0 : (unsigned long long)done,
                    total < 0 ? 0 : (unsigned long long)total);
}

typedef struct {
    char *source;
    char *relative;
    unsigned long long size;
    unsigned long long offset;
    unsigned long long version;
    int rank;
    int codec;
} Entry;

typedef struct {
    Entry *items;
    size_t count;
    size_t capacity;
    int bad;
} EntryList;

static int safe_relative(const char *path) {
    if (!path || !*path || path[0] == '/' || strchr(path, '\\')) return 0;
    const char *p = path;
    while (*p) {
        const char *end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == 0 || (n == 1 && p[0] == '.') ||
            (n == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!end) break;
        p = end + 1;
    }
    return 1;
}

static int collect_entry(void *user, const char *path, unsigned long long size,
                         unsigned long long offset, int codec) {
    EntryList *list = user;
    const char *relative = NULL;
    unsigned long long version = 0;
    int rank = 0;

    if (!strncmp(path, "base/", 5)) {
        relative = path + 5;
        rank = 0;
    } else if (!strncmp(path, "update/", 7)) {
        const char *number = path + 7;
        char *end = NULL;
        errno = 0;
        version = strtoull(number, &end, 10);
        if (errno || end == number || *end != '/') return 0;
        relative = end + 1;
        rank = 1;
    } else {
        // Add-on packages are not wired into the current Clustertruck runtime.
        return 0;
    }

    if (strncmp(relative, "exefs/", 6) && strncmp(relative, "romfs/", 6)) return 0;
    if (!safe_relative(relative) || strlen(path) >= MAX_PATH_TEXT) {
        set_error("The package contains an unsafe or unusually long file path.");
        list->bad = 1;
        return 1;
    }
    if (codec != 0) {
        set_error("The temporary package contains an unsupported compressed entry. The source import was not installed.");
        list->bad = 1;
        return 1;
    }
    if (list->count >= MAX_ENTRIES) {
        set_error("The package contains too many files for this Android importer.");
        list->bad = 1;
        return 1;
    }
    if (list->count == list->capacity) {
        size_t next = list->capacity ? list->capacity * 2 : 256;
        Entry *grown = realloc(list->items, next * sizeof(*grown));
        if (!grown) {
            set_error("Not enough memory to index the extracted game files.");
            list->bad = 1;
            return 1;
        }
        list->items = grown;
        list->capacity = next;
    }
    Entry *e = &list->items[list->count];
    memset(e, 0, sizeof(*e));
    e->source = strdup(path);
    e->relative = strdup(relative);
    if (!e->source || !e->relative) {
        free(e->source);
        free(e->relative);
        set_error("Not enough memory to index the extracted game files.");
        list->bad = 1;
        return 1;
    }
    e->size = size;
    e->offset = offset;
    e->version = version;
    e->rank = rank;
    e->codec = codec;
    list->count++;
    return 0;
}

static int compare_entries(const void *a, const void *b) {
    const Entry *x = a, *y = b;
    if (x->rank != y->rank) return x->rank - y->rank;
    if (x->version < y->version) return -1;
    if (x->version > y->version) return 1;
    return strcmp(x->relative, y->relative);
}

static void free_entries(EntryList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].source);
        free(list->items[i].relative);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int make_parent_directories(const char *file_path) {
    char path[MAX_PATH_TEXT];
    size_t len = strlen(file_path);
    if (!len || len >= sizeof(path)) return -1;
    memcpy(path, file_path, len + 1);
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(path, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return 0;
}

static int write_all(int fd, const void *buffer, size_t bytes) {
    const unsigned char *p = buffer;
    while (bytes) {
        ssize_t n = write(fd, p, bytes);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += (size_t)n;
        bytes -= (size_t)n;
    }
    return 0;
}

static int copy_extent(int source_fd, const char *destination,
                       unsigned long long offset, unsigned long long size) {
    if (make_parent_directories(destination) != 0) return -1;
    int out = open(destination, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) return -1;
    unsigned char *buffer = malloc(COPY_CHUNK);
    if (!buffer) { close(out); return -1; }
    int rc = 0;
    unsigned long long copied = 0;
    while (copied < size) {
        size_t want = size - copied > COPY_CHUNK ? COPY_CHUNK : (size_t)(size - copied);
        ssize_t got;
        do { got = pread(source_fd, buffer, want, (off_t)(offset + copied)); } while (got < 0 && errno == EINTR);
        if (got <= 0 || write_all(out, buffer, (size_t)got) != 0) { rc = -1; break; }
        copied += (unsigned long long)got;
    }
    if (fsync(out) != 0) rc = -1;
    free(buffer);
    close(out);
    return rc;
}

static int mkdir_output(const char *path) {
    if (mkdir(path, 0755) == 0 || errno == EEXIST) {
        struct stat st;
        return stat(path, &st) == 0 && S_ISDIR(st.st_mode) ? 0 : -1;
    }
    return -1;
}

JNIEXPORT jint JNICALL
Java_com_lasrecomp_SwitchPackageImporter_importPackages(JNIEnv *env, jclass cls,
                                                          jobjectArray array, jstring output,
                                                          jobject callback) {
    (void)cls;
    clear_error();
    int count = 0, rc = -1, nup_fd = -1;
    char **paths = read_paths(env, array, &count);
    const char *out_dir = output ? (*env)->GetStringUTFChars(env, output, NULL) : NULL;
    char nup_path[MAX_PATH_TEXT] = {0};
    EntryList entries = {0};
    Progress progress = {env, callback, NULL};
    if (callback) {
        jclass callback_class = (*env)->GetObjectClass(env, callback);
        progress.on = (*env)->GetMethodID(env, callback_class, "on", "(Ljava/lang/String;JJ)V");
        if (!progress.on && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (callback_class) (*env)->DeleteLocalRef(env, callback_class);
    }

    if (!paths || !out_dir || !*out_dir || strlen(out_dir) + 40 >= sizeof(nup_path)) {
        if (!g_wrapper_error[0]) set_error("Could not prepare the package import destination.");
        goto done;
    }
    char base[17];
    unsigned long long estimated = 0;
    if (choose_base_title(paths, count, base, &estimated) != 0) goto done;
    if (mkdir_output(out_dir) != 0) {
        set_error("Could not create the temporary import folder. Check available storage.");
        goto done;
    }
    snprintf(nup_path, sizeof(nup_path), "%s/.clustertruck-import.nup", out_dir);
    unlink(nup_path);
    nximport_set_threads(2);
    nximport_cancel(0);
    if (nximport_write_nup(nup_path, (const char **)paths, count, base, writer_progress, &progress) != 0) {
        if (!g_wrapper_error[0]) set_error(nximport_last_error());
        goto done;
    }

    nup_fd = open(nup_path, O_RDONLY | O_CLOEXEC);
    if (nup_fd < 0) {
        set_error("The temporary package was created but could not be opened for extraction.");
        goto done;
    }
    if (nximport_verify_nup(nup_path, collect_entry, &entries) != 0 || entries.bad) {
        if (!g_wrapper_error[0]) set_error(nximport_last_error());
        goto done;
    }
    if (!entries.count) {
        set_error("The package contains no base/update ExeFS or RomFS files.");
        goto done;
    }
    qsort(entries.items, entries.count, sizeof(entries.items[0]), compare_entries);

    unsigned long long total_bytes = 0;
    for (size_t i = 0; i < entries.count; i++) {
        if (ULLONG_MAX - total_bytes < entries.items[i].size) {
            set_error("The extracted game is too large to process safely.");
            goto done;
        }
        total_bytes += entries.items[i].size;
    }
    unsigned long long done_bytes = 0;
    for (size_t i = 0; i < entries.count; i++) {
        Entry *e = &entries.items[i];
        char destination[MAX_PATH_TEXT];
        int n = snprintf(destination, sizeof(destination), "%s/%s", out_dir, e->relative);
        if (n < 0 || (size_t)n >= sizeof(destination) ||
            copy_extent(nup_fd, destination, e->offset, e->size) != 0) {
            char message[1024];
            snprintf(message, sizeof(message), "Could not extract %s: %s", e->relative, strerror(errno));
            set_error(message);
            goto done;
        }
        done_bytes += e->size;
        report_progress(&progress, "Extracting game files", done_bytes, total_bytes);
    }
    rc = 0;

done:
    if (nup_fd >= 0) close(nup_fd);
    if (nup_path[0]) unlink(nup_path);
    free_entries(&entries);
    free_paths(paths, count);
    if (output && out_dir) (*env)->ReleaseStringUTFChars(env, output, out_dir);
    return rc;
}

JNIEXPORT jstring JNICALL
Java_com_lasrecomp_SwitchPackageImporter_lastError(JNIEnv *env, jclass cls) {
    (void)cls;
    return (*env)->NewStringUTF(env, current_error());
}
