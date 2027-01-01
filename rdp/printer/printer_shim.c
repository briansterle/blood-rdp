/* Client-side CUPS printer backend loaded dynamically via dlopen.
 * No global state; discovery and each print job run on their own thread with bounded memory.
 * Trusted native code. */
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define RPRN_MAX_JOBS 16
#define RPRN_RING_BYTES (1024u * 1024u)
#define RPRN_CHUNK_BYTES (16u * 1024u)
#define RPRN_CONNECT_MS 2000
#define RPRN_IO_TIMEOUT_SEC 1.0
#define RPRN_STALL_MS 10000u
#define RPRN_CLOSE_WAIT_MS 2000u
#define RPRN_MAX_PRINTERS 256u
#define RPRN_FORMAT_AUTO "application/octet-stream"
#define RPRN_HTTP_CONTINUE 100
#define RPRN_HTTP_OK 200
#define RPRN_IPP_OK_MAX 0x0002

typedef struct rprn_cups_dest {
    char *name;
    char *instance;
    int is_default;
    int num_options;
    void *options;
} rprn_cups_dest;

typedef int (*rprn_timeout_cb)(void *http, void *user_data);

typedef struct rprn_lib {
    pthread_mutex_t mu;
    int refs;
    void *dl;
    const char *(*cupsServer)(void);
    int (*ippPort)(void);
    int (*cupsEncryption)(void);
    void *(*httpConnect2)(const char *host, int port, void *addrlist, int family,
                          int encryption, int blocking, int msec, int *cancel);
    void (*httpSetTimeout)(void *http, double timeout, rprn_timeout_cb cb, void *user_data);
    void (*httpClose)(void *http);
    int (*cupsGetDests2)(void *http, rprn_cups_dest **dests);
    void (*cupsFreeDests)(int num_dests, rprn_cups_dest *dests);
    int (*cupsCreateJob)(void *http, const char *name, const char *title,
                         int num_options, void *options);
    int (*cupsStartDocument)(void *http, const char *name, int job_id,
                             const char *docname, const char *format, int last_document);
    int (*cupsWriteRequestData)(void *http, const char *buffer, size_t length);
    int (*cupsFinishDocument)(void *http, const char *name);
    int (*cupsCancelJob2)(void *http, const char *name, int job_id, int purge);
    const char *(*cupsLastErrorString)(void);
} rprn_lib;

typedef struct rprn_dest {
    char *name;
    int is_default;
} rprn_dest;

typedef struct rprn_job {
    rprn_lib *lib;
    char *printer;
    char *title;
    uint32_t id;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int refs;
    uint8_t *ring;
    size_t head;
    size_t len;
    int closing;
    int cancel;
    int failed;
    int done;
    uint64_t written;
    uint64_t last_progress_ms;
} rprn_job;

typedef struct rprn_cups {
    pthread_mutex_t mu;
    int refs;
    int state; /* 0 = discovering, 1 = ready, -1 = failed */
    int cancel;
    char *filter;
    char error[256];
    rprn_lib *lib;
    rprn_dest *dests;
    size_t dest_count;
    rprn_job *jobs[RPRN_MAX_JOBS];
    rprn_job *finishing[RPRN_MAX_JOBS];
    uint32_t next_id;
} rprn_cups;

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static char *dup_bytes(const char *s, size_t n) {
    char *out = malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static rprn_lib *lib_ref(rprn_lib *lib) {
    if (!lib) return NULL;
    pthread_mutex_lock(&lib->mu);
    lib->refs++;
    pthread_mutex_unlock(&lib->mu);
    return lib;
}

static void lib_unref(rprn_lib *lib) {
    if (!lib) return;
    int drop = 0;
    pthread_mutex_lock(&lib->mu);
    if (--lib->refs == 0) drop = 1;
    pthread_mutex_unlock(&lib->mu);
    if (drop) {
        /* libcups registers a pthread_key_create destructor, so leave the mapping loaded. */
        pthread_mutex_destroy(&lib->mu);
        free(lib);
    }
}

#define LOAD_SYM(lib, field) do { \
    *(void **)&(lib)->field = dlsym((lib)->dl, #field); \
    if (!(lib)->field) ok = 0; \
} while (0)

static rprn_lib *lib_open(char *err, size_t err_cap) {
    static const char *const names[] = {
#if defined(__APPLE__)
        "libcups.2.dylib", "libcups.dylib"
#else
        "libcups.so.2", "libcups.so"
#endif
    };
    void *dl = NULL;
    for (size_t i = 0; i < sizeof names / sizeof *names && !dl; i++) {
        dl = dlopen(names[i], RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
    }
    if (!dl) {
        copy_str(err, err_cap, dlerror());
        return NULL;
    }
    rprn_lib *lib = calloc(1, sizeof *lib);
    if (!lib) {
        dlclose(dl);
        copy_str(err, err_cap, "out of memory");
        return NULL;
    }
    pthread_mutex_init(&lib->mu, NULL);
    lib->refs = 1;
    lib->dl = dl;
    int ok = 1;
    LOAD_SYM(lib, cupsServer);
    LOAD_SYM(lib, ippPort);
    LOAD_SYM(lib, cupsEncryption);
    LOAD_SYM(lib, httpConnect2);
    LOAD_SYM(lib, httpSetTimeout);
    LOAD_SYM(lib, httpClose);
    LOAD_SYM(lib, cupsGetDests2);
    LOAD_SYM(lib, cupsFreeDests);
    LOAD_SYM(lib, cupsCreateJob);
    LOAD_SYM(lib, cupsStartDocument);
    LOAD_SYM(lib, cupsWriteRequestData);
    LOAD_SYM(lib, cupsFinishDocument);
    LOAD_SYM(lib, cupsCancelJob2);
    LOAD_SYM(lib, cupsLastErrorString);
    if (!ok) {
        copy_str(err, err_cap, "missing libcups symbols");
        lib_unref(lib);
        return NULL;
    }
    return lib;
}

static void job_unref(rprn_job *j) {
    if (!j) return;
    int drop = 0;
    pthread_mutex_lock(&j->mu);
    if (--j->refs == 0) drop = 1;
    pthread_mutex_unlock(&j->mu);
    if (drop) {
        lib_unref(j->lib);
        free(j->printer);
        free(j->title);
        free(j->ring);
        pthread_cond_destroy(&j->cv);
        pthread_mutex_destroy(&j->mu);
        free(j);
    }
}

static void cups_unref(rprn_cups *c) {
    if (!c) return;
    int drop = 0;
    pthread_mutex_lock(&c->mu);
    if (--c->refs == 0) drop = 1;
    pthread_mutex_unlock(&c->mu);
    if (drop) {
        for (size_t i = 0; i < c->dest_count; i++) free(c->dests[i].name);
        free(c->dests);
        free(c->filter);
        lib_unref(c->lib);
        pthread_mutex_destroy(&c->mu);
        free(c);
    }
}

static int discover_timeout_cb(void *http, void *user_data) {
    (void)http;
    rprn_cups *c = user_data;
    int stop;
    pthread_mutex_lock(&c->mu);
    stop = c->cancel;
    pthread_mutex_unlock(&c->mu);
    return stop ? 0 : 0; /* single RPRN_CONNECT_MS timeout for discovery */
}

static void *discover_thread(void *arg) {
    rprn_cups *c = arg;
    char err[256] = {0};
    rprn_lib *lib = lib_open(err, sizeof err);
    if (!lib) {
        pthread_mutex_lock(&c->mu);
        copy_str(c->error, sizeof c->error, err);
        c->state = -1;
        pthread_mutex_unlock(&c->mu);
        cups_unref(c);
        return NULL;
    }

    void *http = lib->httpConnect2(lib->cupsServer(), lib->ippPort(), NULL, AF_UNSPEC,
                                   lib->cupsEncryption(), 1, RPRN_CONNECT_MS, &c->cancel);
    if (!http) {
        pthread_mutex_lock(&c->mu);
        snprintf(c->error, sizeof c->error, "cannot connect to CUPS (%s:%d)",
                 lib->cupsServer() ? lib->cupsServer() : "", lib->ippPort());
        c->state = -1;
        pthread_mutex_unlock(&c->mu);
        lib_unref(lib);
        cups_unref(c);
        return NULL;
    }
    lib->httpSetTimeout(http, (double)RPRN_CONNECT_MS / 1000.0, discover_timeout_cb, c);

    rprn_cups_dest *raw = NULL;
    int count = lib->cupsGetDests2(http, &raw);
    lib->httpClose(http);

    if (count < 0) {
        pthread_mutex_lock(&c->mu);
        copy_str(c->error, sizeof c->error, lib->cupsLastErrorString());
        c->state = -1;
        pthread_mutex_unlock(&c->mu);
        lib_unref(lib);
        cups_unref(c);
        return NULL;
    }

    rprn_dest *list = NULL;
    size_t kept = 0;
    int have_default = 0;
    if (count > 0) {
        size_t cap = (size_t)count;
        if (cap > RPRN_MAX_PRINTERS) cap = RPRN_MAX_PRINTERS;
        list = calloc(cap, sizeof *list);
        if (list) {
            for (int i = 0; i < count && kept < cap; i++) {
                if (raw[i].instance != NULL || !raw[i].name) continue;
                if (c->filter && strcmp(raw[i].name, c->filter) != 0) continue;
                list[kept].name = dup_bytes(raw[i].name, strlen(raw[i].name));
                if (!list[kept].name) continue;
                list[kept].is_default = raw[i].is_default != 0;
                if (list[kept].is_default) have_default = 1;
                kept++;
            }
            if (!have_default && kept > 0) list[0].is_default = 1;
        }
    }
    if (raw) lib->cupsFreeDests(count, raw);

    pthread_mutex_lock(&c->mu);
    c->lib = lib;
    c->dests = list;
    c->dest_count = kept;
    if (c->filter && kept == 0) {
        snprintf(c->error, sizeof c->error, "printer '%s' not found in CUPS", c->filter);
    }
    c->state = 1;
    pthread_mutex_unlock(&c->mu);
    cups_unref(c);
    return NULL;
}

static int job_timeout_cb(void *http, void *user_data) {
    (void)http;
    rprn_job *j = user_data;
    int stop;
    pthread_mutex_lock(&j->mu);
    uint64_t elapsed = now_ms() - j->last_progress_ms;
    stop = j->cancel || elapsed >= RPRN_STALL_MS;
    pthread_mutex_unlock(&j->mu);
    return stop ? 0 : 1;
}

static void job_mark_failed(rprn_job *j) {
    pthread_mutex_lock(&j->mu);
    j->failed = 1;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
}

static void cancel_cups_job(rprn_lib *lib, const char *printer, int cups_id) {
    /* A streaming POST connection cannot safely carry a Cancel-Job IPP request. */
    int never = 0;
    void *http = lib->httpConnect2(lib->cupsServer(), lib->ippPort(), NULL, AF_UNSPEC,
                                   lib->cupsEncryption(), 1, RPRN_CONNECT_MS, &never);
    if (!http) return;
    lib->httpSetTimeout(http, (double)RPRN_CONNECT_MS / 1000.0, NULL, NULL);
    lib->cupsCancelJob2(http, printer, cups_id, 0);
    lib->httpClose(http);
}

static void *job_thread(void *arg) {
    rprn_job *j = arg;
    rprn_lib *lib = j->lib;
    uint8_t *chunk = malloc(RPRN_CHUNK_BYTES);
    void *http = NULL;
    int cups_id = 0;
    int finished_ok = 0;

    if (!chunk) {
        job_mark_failed(j);
        goto done;
    }

    http = lib->httpConnect2(lib->cupsServer(), lib->ippPort(), NULL, AF_UNSPEC,
                             lib->cupsEncryption(), 1, RPRN_CONNECT_MS, &j->cancel);
    if (!http) {
        job_mark_failed(j);
        goto done;
    }
    pthread_mutex_lock(&j->mu);
    j->last_progress_ms = now_ms();
    int cancelled = j->cancel;
    pthread_mutex_unlock(&j->mu);
    if (cancelled) goto done;

    lib->httpSetTimeout(http, RPRN_IO_TIMEOUT_SEC, job_timeout_cb, j);

    cups_id = lib->cupsCreateJob(http, j->printer, j->title, 0, NULL);
    if (cups_id <= 0) {
        job_mark_failed(j);
        goto done;
    }
    pthread_mutex_lock(&j->mu);
    j->last_progress_ms = now_ms();
    cancelled = j->cancel;
    pthread_mutex_unlock(&j->mu);
    if (cancelled) goto done;

    int start_rc = lib->cupsStartDocument(http, j->printer, cups_id, j->title, RPRN_FORMAT_AUTO, 1);
    if (start_rc != RPRN_HTTP_CONTINUE && start_rc != RPRN_HTTP_OK) {
        job_mark_failed(j);
        goto done;
    }

    for (;;) {
        size_t take = 0;
        int do_close = 0;
        pthread_mutex_lock(&j->mu);
        while (j->len == 0 && !j->closing && !j->cancel) {
            pthread_cond_wait(&j->cv, &j->mu);
        }
        if (j->cancel) {
            pthread_mutex_unlock(&j->mu);
            goto done;
        }
        if (j->len > 0) {
            take = j->len < RPRN_CHUNK_BYTES ? j->len : RPRN_CHUNK_BYTES;
            size_t first = RPRN_RING_BYTES - j->head;
            if (first > take) first = take;
            memcpy(chunk, j->ring + j->head, first);
            if (take > first) memcpy(chunk + first, j->ring, take - first);
            j->head = (j->head + take) % RPRN_RING_BYTES;
            j->len -= take;
            pthread_cond_broadcast(&j->cv);
        } else if (j->closing) {
            do_close = 1;
        }
        pthread_mutex_unlock(&j->mu);

        if (take > 0) {
            int wrc = lib->cupsWriteRequestData(http, (const char *)chunk, take);
            if (wrc != RPRN_HTTP_CONTINUE && wrc != RPRN_HTTP_OK) {
                job_mark_failed(j);
                goto done;
            }
            pthread_mutex_lock(&j->mu);
            j->written += (uint64_t)take;
            j->last_progress_ms = now_ms();
            pthread_mutex_unlock(&j->mu);
        } else if (do_close) {
            break;
        }
    }

    pthread_mutex_lock(&j->mu);
    int should_finish = !j->cancel && !j->failed && j->written > 0;
    pthread_mutex_unlock(&j->mu);
    if (should_finish) {
        int frc = lib->cupsFinishDocument(http, j->printer);
        if (frc >= 0 && frc <= RPRN_IPP_OK_MAX) {
            finished_ok = 1;
        } else {
            job_mark_failed(j);
        }
    }

done:
    if (http) lib->httpClose(http);
    if (cups_id > 0 && !finished_ok) {
        /* Cancel aborted, failed, or empty jobs so nothing partial prints. */
        cancel_cups_job(lib, j->printer, cups_id);
    }
    free(chunk);
    pthread_mutex_lock(&j->mu);
    j->done = 1;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    job_unref(j);
    return NULL;
}

static void track_finishing(rprn_cups *c, rprn_job *j) {
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (c->finishing[i]) {
            int is_done;
            pthread_mutex_lock(&c->finishing[i]->mu);
            is_done = c->finishing[i]->done;
            pthread_mutex_unlock(&c->finishing[i]->mu);
            if (is_done) {
                job_unref(c->finishing[i]);
                c->finishing[i] = NULL;
            }
        }
    }
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (!c->finishing[i]) {
            c->finishing[i] = j;
            return;
        }
    }
    job_unref(j);
}

static int find_job_slot(rprn_cups *c, uint32_t job_id) {
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (c->jobs[i] && c->jobs[i]->id == job_id) return i;
    }
    return -1;
}

rprn_cups *rprn_open(const uint8_t *filter, size_t filter_len) {
    rprn_cups *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    pthread_mutex_init(&c->mu, NULL);
    c->refs = 2; /* main + discovery thread */
    c->state = 0;
    c->next_id = 1;
    if (filter && filter_len > 0) {
        c->filter = dup_bytes((const char *)filter, filter_len);
        if (!c->filter) {
            pthread_mutex_destroy(&c->mu);
            free(c);
            return NULL;
        }
    }
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, discover_thread, c) != 0) {
        pthread_attr_destroy(&attr);
        copy_str(c->error, sizeof c->error, "cannot start CUPS discovery thread");
        c->state = -1;
        c->refs = 1;
        return c;
    }
    pthread_attr_destroy(&attr);
    return c;
}

int32_t rprn_state(rprn_cups *c) {
    if (!c) return -1;
    pthread_mutex_lock(&c->mu);
    int s = c->state;
    pthread_mutex_unlock(&c->mu);
    return s;
}

uint64_t rprn_count(rprn_cups *c) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    uint64_t n = c->state == 1 ? (uint64_t)c->dest_count : 0;
    pthread_mutex_unlock(&c->mu);
    return n;
}

uint64_t rprn_name(rprn_cups *c, uint64_t index, uint8_t *out, uint64_t cap) {
    if (!c || !out || cap == 0) return 0;
    uint64_t n = 0;
    pthread_mutex_lock(&c->mu);
    if (c->state == 1 && index < c->dest_count && c->dests[index].name) {
        size_t len = strlen(c->dests[index].name);
        if (len > cap) len = (size_t)cap;
        memcpy(out, c->dests[index].name, len);
        n = (uint64_t)len;
    }
    pthread_mutex_unlock(&c->mu);
    return n;
}

int32_t rprn_is_default(rprn_cups *c, uint64_t index) {
    if (!c) return 0;
    int d = 0;
    pthread_mutex_lock(&c->mu);
    if (c->state == 1 && index < c->dest_count) d = c->dests[index].is_default;
    pthread_mutex_unlock(&c->mu);
    return d;
}

uint64_t rprn_error(rprn_cups *c, uint8_t *out, uint64_t cap) {
    if (!c || !out || cap == 0) return 0;
    uint64_t n = 0;
    pthread_mutex_lock(&c->mu);
    size_t len = strlen(c->error);
    if (len > cap) len = (size_t)cap;
    if (len > 0) memcpy(out, c->error, len);
    n = (uint64_t)len;
    pthread_mutex_unlock(&c->mu);
    return n;
}

uint32_t rprn_job_open(rprn_cups *c, uint64_t printer_index) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mu);
    if (c->state != 1 || !c->lib || printer_index >= c->dest_count) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    int slot = -1;
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (!c->jobs[i]) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    uint32_t id = c->next_id++;
    if (c->next_id == 0) c->next_id = 1;
    char title[64];
    snprintf(title, sizeof title, "blood-rdp job %u", id);
    rprn_job *j = calloc(1, sizeof *j);
    if (!j) {
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    j->ring = malloc(RPRN_RING_BYTES);
    j->printer = dup_bytes(c->dests[printer_index].name, strlen(c->dests[printer_index].name));
    j->title = dup_bytes(title, strlen(title));
    if (!j->ring || !j->printer || !j->title) {
        free(j->ring);
        free(j->printer);
        free(j->title);
        free(j);
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    j->lib = lib_ref(c->lib);
    j->id = id;
    j->refs = 2; /* handle + worker */
    j->last_progress_ms = now_ms();
    pthread_mutex_init(&j->mu, NULL);
    pthread_cond_init(&j->cv, NULL);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, job_thread, j) != 0) {
        pthread_attr_destroy(&attr);
        j->refs = 1;
        job_unref(j);
        pthread_mutex_unlock(&c->mu);
        return 0;
    }
    pthread_attr_destroy(&attr);
    c->jobs[slot] = j;
    pthread_mutex_unlock(&c->mu);
    return id;
}

/* Returns bytes queued (0..len), -1 if job failed, or -2 if job id does not exist. */
int64_t rprn_job_write(rprn_cups *c, uint32_t job_id, const uint8_t *data, size_t len) {
    if (!c) return -2;
    pthread_mutex_lock(&c->mu);
    int slot = find_job_slot(c, job_id);
    if (slot < 0) {
        pthread_mutex_unlock(&c->mu);
        return -2;
    }
    rprn_job *j = c->jobs[slot];
    pthread_mutex_lock(&j->mu);
    j->refs++;
    pthread_mutex_unlock(&j->mu);
    pthread_mutex_unlock(&c->mu);

    int64_t result = 0;
    pthread_mutex_lock(&j->mu);
    if (j->failed || j->cancel || j->done) {
        result = -1;
    } else if (len > 0) {
        size_t free_bytes = RPRN_RING_BYTES - j->len;
        size_t n = len < free_bytes ? len : free_bytes;
        if (n > 0) {
            size_t tail = (j->head + j->len) % RPRN_RING_BYTES;
            size_t first = RPRN_RING_BYTES - tail;
            if (first > n) first = n;
            memcpy(j->ring + tail, data, first);
            if (n > first) memcpy(j->ring, data + first, n - first);
            j->len += n;
            pthread_cond_broadcast(&j->cv);
        }
        result = (int64_t)n;
    }
    pthread_mutex_unlock(&j->mu);
    job_unref(j);
    return result;
}

/* Returns 0 on clean close, -1 if the job had already failed, -2 if unknown job id. */
int32_t rprn_job_close(rprn_cups *c, uint32_t job_id) {
    if (!c) return -2;
    pthread_mutex_lock(&c->mu);
    int slot = find_job_slot(c, job_id);
    if (slot < 0) {
        pthread_mutex_unlock(&c->mu);
        return -2;
    }
    rprn_job *j = c->jobs[slot];
    c->jobs[slot] = NULL;
    pthread_mutex_lock(&j->mu);
    int failed = j->failed;
    j->closing = 1;
    pthread_cond_broadcast(&j->cv);
    pthread_mutex_unlock(&j->mu);
    track_finishing(c, j);
    pthread_mutex_unlock(&c->mu);
    return failed ? -1 : 0;
}

void rprn_job_cancel_all(rprn_cups *c) {
    if (!c) return;
    rprn_job *cancelled[RPRN_MAX_JOBS] = {0};
    pthread_mutex_lock(&c->mu);
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        cancelled[i] = c->jobs[i];
        c->jobs[i] = NULL;
    }
    pthread_mutex_unlock(&c->mu);
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (!cancelled[i]) continue;
        pthread_mutex_lock(&cancelled[i]->mu);
        cancelled[i]->cancel = 1;
        pthread_cond_broadcast(&cancelled[i]->cv);
        pthread_mutex_unlock(&cancelled[i]->mu);
        job_unref(cancelled[i]);
    }
}

void rprn_close(rprn_cups *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->cancel = 1;
    rprn_job *active[RPRN_MAX_JOBS];
    rprn_job *finishing[RPRN_MAX_JOBS];
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        active[i] = c->jobs[i];
        c->jobs[i] = NULL;
        finishing[i] = c->finishing[i];
        c->finishing[i] = NULL;
    }
    pthread_mutex_unlock(&c->mu);

    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        if (!active[i]) continue;
        pthread_mutex_lock(&active[i]->mu);
        active[i]->cancel = 1;
        pthread_cond_broadcast(&active[i]->cv);
        pthread_mutex_unlock(&active[i]->mu);
        job_unref(active[i]);
    }

    /* Wait briefly for cleanly closed jobs so cupsFinishDocument finishes before process exit. */
    uint64_t deadline = now_ms() + RPRN_CLOSE_WAIT_MS;
    for (int i = 0; i < RPRN_MAX_JOBS; i++) {
        rprn_job *j = finishing[i];
        if (!j) continue;
        pthread_mutex_lock(&j->mu);
        while (!j->done) {
            uint64_t now = now_ms();
            if (now >= deadline) break;
            uint64_t rem = deadline - now;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += (time_t)(rem / 1000u);
            ts.tv_nsec += (long)((rem % 1000u) * 1000000u);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            if (pthread_cond_timedwait(&j->cv, &j->mu, &ts) == ETIMEDOUT) break;
        }
        pthread_mutex_unlock(&j->mu);
        job_unref(j);
    }

    cups_unref(c);
}
