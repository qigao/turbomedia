#include "room_service_customers.h"
#include "turbo_media_caller.h"
#include <core/tstr.h>
#include <core/clock.h>
#include <file/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    DIRECTORY_BYTES = 1024 * 1024, CUSTOMER_LIMIT = 1024, TICKET_LIMIT = 8,
    CDR_LINE_BYTES = 768, HISTORY_LIMIT = 5
};

struct room_customer_store {
    json_value_t *directory;
    const json_value_t *customers;
    json_value_t *records[ROOM_CUSTOMER_CDR_LIMIT];
    /* The journal index doubles as the FIFO. [0, committed) is immutable
       history, [committed, count) is owned by the single writer. */
    size_t count, committed, reserved;
    file_t journal;
    sync_mutex_t lock;
    sync_cond_t ready;
    sync_thread_t writer;
    bool started, stopping, failed, rejected;
};

static const char *field(const json_value_t *obj, const char *key, size_t max) {
    const json_value_t *v = json_object_get(obj, key);
    if (!v || json_type(v) != JSON_STRING || json_string_len(v) > max) return NULL;
    const char *s = json_string(v);
    return s && strlen(s) == json_string_len(v) ? s : NULL;
}

static int text_field(const json_value_t *obj, const char *key, size_t max) {
    const char *s = field(obj, key, max);
    return s && *s;
}

static int id_valid(const char *s) {
    return turbo_media_path_id_valid(s, TURBO_PARTICIPANT_ID_MAX) &&
           strcmp(s, ".") && strcmp(s, "..");
}

static int matches(const json_value_t *obj, const char *key, const char *expected) {
    const char *s = field(obj, key, strlen(expected));
    return s && !strcmp(s, expected);
}

static int validate_profile(const json_value_t *p) {
    const char *phone = field(p, "phone", TURBO_CALLER_BYTES - 1);
    const char *rtc = field(p, "rtc_id", TURBO_PARTICIPANT_ID_MAX - 1);
    const json_value_t *tickets = json_object_get(p, "tickets");
    if (json_object_size(p) != 6 || !id_valid(field(p, "id", TURBO_PARTICIPANT_ID_MAX - 1)) ||
        !text_field(p, "name", 128) || !text_field(p, "tier", 48) ||
        !rtc || !phone || (!*rtc && !*phone) || (*rtc && !id_valid(rtc)) ||
        (*phone && !turbo_caller_number_valid(phone, strlen(phone))) ||
        !tickets || json_type(tickets) != JSON_ARRAY || json_array_size(tickets) > TICKET_LIMIT)
        return -1;
    for (size_t i = 0; i < json_array_size(tickets); ++i) {
        const json_value_t *t = json_array_get(tickets, i);
        if (json_object_size(t) != 3 || !id_valid(field(t, "id", TURBO_PARTICIPANT_ID_MAX - 1)) ||
            !text_field(t, "title", 160) || !text_field(t, "status", 48)) return -1;
    }
    return 0;
}

static int load_directory(room_customer_store *s, const room_service_app_config_t *config) {
    file_t fd = fs_open(config->ccxml_customer_file, SALTS_FS_O_RDONLY, 0);
    if (fd == SALTS_INVALID_FILE) return -1;
    char *buf = malloc(DIRECTORY_BYTES + 1u);
    size_t used = 0;
    int n = -1;
    while (buf && used <= DIRECTORY_BYTES &&
           (n = fs_read(fd, buf + used, DIRECTORY_BYTES + 1u - used)) > 0)
        used += (size_t)n;
    if (fs_close(fd) == 0 && !n && used && !memchr(buf, '\0', used))
        s->directory = json_parse(buf, used);
    free(buf);
    if (!s->directory || json_object_size(s->directory) != 3 ||
        !matches(s->directory, "tenant", config->ccxml_prompt_worker_tenant) ||
        !matches(s->directory, "room", config->ccxml_room_id)) return -1;
    s->customers = json_object_get(s->directory, "customers");
    if (!s->customers || json_type(s->customers) != JSON_ARRAY ||
        json_array_size(s->customers) > CUSTOMER_LIMIT) return -1;
    for (size_t i = 0; i < json_array_size(s->customers); ++i) {
        const json_value_t *p = json_array_get(s->customers, i);
        if (validate_profile(p)) return -1;
        const char *phone = json_get_string(p, "phone"), *rtc = json_get_string(p, "rtc_id");
        for (size_t j = 0; j < i; ++j) {
            const json_value_t *q = json_array_get(s->customers, j);
            if (matches(q, "id", json_get_string(p, "id")) ||
                (*phone && matches(q, "phone", phone)) || (*rtc && matches(q, "rtc_id", rtc)))
                return -1;
        }
    }
    return 0;
}

static int duration(const json_value_t *obj, const char *key, uint64_t *out) {
    const json_value_t *v = json_object_get(obj, key);
    if (!v || json_type(v) != JSON_NUMBER) return -1;
    const double n = json_number(v);
    if (!(n >= 0 && n <= 9007199254740991.0) || (double)(uint64_t)n != n) return -1;
    *out = (uint64_t)n;
    return 0;
}

static int parse_ticket(const json_value_t *input, room_ticket *out) {
    if (!input || json_type(input) != JSON_OBJECT || json_object_size(input) != 3) return -1;
    const char *title = field(input, "title", ROOM_TICKET_TITLE_BYTES);
    uint64_t revision;
    if (!title || !*title || !title[strspn(title, " ")] ||
        !vstr_utf8_valid(vstr_from_buf(title, strlen(title))) ||
        duration(input, "revision", &revision) || revision > UINT32_MAX) return -1;
    for (const unsigned char *p = (const unsigned char *)title; *p; ++p)
        if (*p < 32 || *p == 127) return -1;
    out->resolved = matches(input, "status", "resolved");
    if (!out->resolved && !matches(input, "status", "open")) return -1;
    memcpy(out->title, title, strlen(title) + 1);
    out->revision = (uint32_t)revision;
    return 0;
}

int room_ticket_update(room_ticket *ticket, const json_value_t *input) {
    room_ticket next = {0};
    if (parse_ticket(input, &next) || next.revision == UINT32_MAX) return -1;
    if (next.revision != ticket->revision) return 1;
    ++next.revision;
    *ticket = next;
    return 0;
}

static json_value_t *ticket_object(const room_ticket *ticket) {
    json_value_t *obj = json_create_object();
    if (obj && json_object_set_string(obj, "title", ticket->title) &&
        json_object_set_string(obj, "status", ticket->resolved ? "resolved" : "open") &&
        json_object_set_number(obj, "revision", (double)ticket->revision)) return obj;
    json_free(obj);
    return NULL;
}

char *room_ticket_json(const room_ticket *ticket) {
    json_value_t *obj = ticket_object(ticket);
    if (!obj) return NULL;
    size_t n = 0;
    char *out = json_serialize(obj, &n);
    json_free(obj);
    return out;
}

static int valid_record(const room_customer_store *s, const json_value_t *r) {
    if (!r || json_type(r) != JSON_OBJECT) return 0;
    const json_value_t *ticket = json_object_get(r, "ticket");
    if (json_object_size(r) != (ticket ? 13u : 12u) ||
        !matches(r, "tenant", json_get_string(s->directory, "tenant")) ||
        !matches(r, "room", json_get_string(s->directory, "room"))) return 0;
    const char *id = field(r, "interaction_id", TURBO_MEDIA_CALL_GRANT_ID_SIZE - 1);
    const char *agent = field(r, "agent_id", TURBO_CALL_CENTER_ENDPOINT_ID_MAX - 1);
    const char *customer = field(r, "customer_id", TURBO_PARTICIPANT_ID_MAX - 1);
    uint64_t start, total, wait, talk;
    if (!id || !turbo_media_interaction_id_valid(id, strlen(id)) ||
        !agent || (*agent && !id_valid(agent)) || !customer || (*customer && !id_valid(customer)) ||
        duration(r, "started_at", &start) || !start || duration(r, "duration_ms", &total) ||
        duration(r, "queue_ms", &wait) || wait > total || duration(r, "talk_ms", &talk) ||
        talk > total - wait || (!*agent && talk)) return 0;
    if (ticket) {
        room_ticket decoded;
        if (!*agent || parse_ticket(ticket, &decoded) || !decoded.revision) return 0;
    }
    const int sip = matches(r, "channel", "sip");
    if ((!sip && !matches(r, "channel", "rtc")) ||
        (*customer ? !matches(r, "match", sip ? "number_hint" : "rtc_account") :
                     !matches(r, "match", "anonymous"))) return 0;
    return matches(r, "outcome", "failed") || matches(r, "outcome", "timeout") ||
           matches(r, "outcome", "shutdown") || (*agent ? matches(r, "outcome", "answered") :
           (matches(r, "outcome", "abandoned") || matches(r, "outcome", "ivr")));
}

static int load_journal(room_customer_store *s, const char *path) {
    s->journal = fs_open(path, SALTS_FS_O_RDWR | SALTS_FS_O_CREAT | SALTS_FS_O_APPEND, 0600);
    if (s->journal == SALTS_INVALID_FILE ||
        /* Lock a sentinel beyond the maximum journal size. Windows range
           locks over the data would also block read-only reporting. */
        fs_lock(s->journal, SALTS_FS_LOCK_EXCLUSIVE | SALTS_FS_LOCK_NONBLOCK,
                ROOM_CUSTOMER_CDR_LIMIT * CDR_LINE_BYTES, 1) != 0 ||
        fs_seek(s->journal, 0, SEEK_SET) != 0) return -1;
    char buf[8192], line[CDR_LINE_BYTES];
    size_t used = 0;
    int n;
    while ((n = fs_read(s->journal, buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; ++i) {
            if (s->count == ROOM_CUSTOMER_CDR_LIMIT || used == sizeof(line) || !buf[i]) return -1;
            if (buf[i] != '\n') {
                line[used++] = buf[i];
                continue;
            }
            json_value_t *r = json_parse(line, used);
            if (!valid_record(s, r)) {
                json_free(r);
                return -1;
            }
            s->records[s->count++] = r;
            used = 0;
        }
    }
    return n == 0 && !used ? 0 : -1;
}

static int persist_record(file_t journal, const json_value_t *record) {
    size_t n = 0;
    char *line = json_serialize(record, &n);
    int rc = -1;
    if (line && n < CDR_LINE_BYTES) {
        line[n++] = '\n';
        if (fs_write(journal, line, n) == (int)n) {
#ifdef ROOM_SERVICE_ENABLE_TEST_HOOKS
            rc = room_customer_test_fsync(journal);
#else
            rc = fs_fsync(journal);
#endif
        }
    }
    json_serialize_free(line);
    return rc;
}

static void write_records(void *context) {
    room_customer_store *s = context;
    sync_mutex_lock(&s->lock);
    for (;;) {
        while (!s->failed && !s->stopping && s->committed == s->count)
            sync_cond_wait(&s->ready, &s->lock);
        if (s->failed || s->committed == s->count) break;
        const json_value_t *record = s->records[s->committed];
        sync_mutex_unlock(&s->lock);
        const int rc = persist_record(s->journal, record);
        sync_mutex_lock(&s->lock);
        if (rc == 0) ++s->committed;
        else s->failed = true;
    }
    sync_mutex_unlock(&s->lock);
}

room_customer_store *room_customers_open(const room_service_app_config_t *config) {
    room_customer_store *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->journal = SALTS_INVALID_FILE;
    sync_mutex_init(&s->lock);
    sync_cond_init(&s->ready);
    if (load_directory(s, config) || load_journal(s, config->ccxml_cdr_file)) {
        room_customers_close(&s);
        return NULL;
    }
    s->committed = s->count;
    if (sync_thread_create(&s->writer, write_records, s) != SALTS_OK) {
        room_customers_close(&s);
        return NULL;
    }
    s->started = true;
    return s;
}

int room_customers_close(room_customer_store **store) {
    room_customer_store *s = *store;
    if (!s) return 0;
    if (s->started) {
        sync_mutex_lock(&s->lock);
        s->stopping = true;
        sync_cond_signal(&s->ready);
        sync_mutex_unlock(&s->lock);
        if (sync_thread_join(&s->writer) != SALTS_OK) return -1;
    }
    int rc = s->journal == SALTS_INVALID_FILE ? 0 : fs_close(s->journal);
    if (s->reserved || s->failed || s->rejected || s->committed != s->count) rc = -1;
    sync_cond_destroy(&s->ready);
    sync_mutex_destroy(&s->lock);
    for (size_t i = 0; i < s->count; ++i) json_free(s->records[i]);
    json_free(s->directory);
    free(s);
    *store = NULL;
    return rc;
}

int room_customer_begin(room_customer_store *s, room_interaction *call,
                        const char *sip_number, const char *rtc_id) {
    if (!s) return turbo_media_generate_id(call->id);
    const time_t now = time(NULL);
    if (now <= 0) return -1;
    sync_mutex_lock(&s->lock);
    if (s->failed || s->rejected || s->stopping || s->count + s->reserved >= ROOM_CUSTOMER_CDR_LIMIT ||
        turbo_media_generate_id(call->id)) {
        sync_mutex_unlock(&s->lock);
        return -1;
    }
    ++s->reserved;
    sync_mutex_unlock(&s->lock);
    call->record_number = 0;
    call->started_at = (uint64_t)now;
    call->started_ms = monotonic_ms();
    call->channel = sip_number ? "sip" : "rtc";
    call->match = "anonymous";
    const char *alias = sip_number ? sip_number : rtc_id;
    if (!alias || !*alias) return 0;
    for (size_t i = 0; i < json_array_size(s->customers); ++i) {
        const json_value_t *p = json_array_get(s->customers, i);
        if (matches(p, sip_number ? "phone" : "rtc_id", alias)) {
            call->profile = p;
            call->match = sip_number ? "number_hint" : "rtc_account";
            break;
        }
    }
    return 0;
}

void room_customer_cancel(room_customer_store *s, room_interaction *call) {
    sync_mutex_lock(&s->lock);
    --s->reserved;
    sync_mutex_unlock(&s->lock);
    *call = (room_interaction){0};
}

static const char *customer_id(const room_interaction *call) {
    return call->profile ? json_get_string(call->profile, "id") : "";
}

static json_value_t *new_record(const room_customer_store *s, const room_interaction *call) {
    const uint64_t end = call->stopped_ms;
    const uint64_t waiting_until = call->answered_ms ? call->answered_ms : end;
    if (end < call->started_ms || waiting_until > end ||
        (call->queued_ms && (call->queued_ms < call->started_ms || call->queued_ms > waiting_until)) ||
        (call->answered_ms && !call->queued_ms)) return NULL;
    const uint64_t wait = call->queued_ms ? waiting_until - call->queued_ms : 0;
    const uint64_t talk = call->answered_ms ? end - call->answered_ms : 0;
    const char *outcome = call->outcome ? call->outcome : call->answered_ms ? "answered" :
                          call->queued_ms ? "abandoned" : "ivr";
    json_value_t *r = json_create_object();
    if (!r || !json_object_set_string(r, "tenant", json_get_string(s->directory, "tenant")) ||
        !json_object_set_string(r, "room", json_get_string(s->directory, "room")) ||
        !json_object_set_string(r, "interaction_id", call->id) ||
        !json_object_set_string(r, "customer_id", customer_id(call)) ||
        !json_object_set_string(r, "agent_id", call->agent) ||
        !json_object_set_string(r, "channel", call->channel) ||
        !json_object_set_string(r, "match", call->match) ||
        !json_object_set_string(r, "outcome", outcome) ||
        !json_object_set_number(r, "started_at", (double)call->started_at) ||
        !json_object_set_number(r, "duration_ms", (double)(end - call->started_ms)) ||
        !json_object_set_number(r, "queue_ms", (double)wait) ||
        !json_object_set_number(r, "talk_ms", (double)talk)) {
        json_free(r);
        return NULL;
    }
    if (call->ticket.revision) {
        json_value_t *ticket = ticket_object(&call->ticket);
        if (!ticket || !json_object_add_checked(r, "ticket", ticket)) {
            json_free(ticket);
            json_free(r);
            return NULL;
        }
    }
    return r;
}

int room_customer_finish(room_customer_store *s, room_interaction *call) {
    sync_mutex_lock(&s->lock);
    if (!call->record_number) {
        /* At most one reservation per live CCXML slot. A record owns all
           its strings, so the writer never touches the call or directory. */
        json_value_t *row = s->failed || s->rejected ? NULL : new_record(s, call);
        --s->reserved;
        if (row) {
            s->records[s->count++] = row;
            call->record_number = s->count;
            sync_cond_signal(&s->ready);
        } else {
            /* A construction failure closes admission, but earlier rows
               may still be in fsync. Their actual result remains binding. */
            s->rejected = true;
            call->record_number = SIZE_MAX;
        }
    }
    const int rc = call->record_number <= s->committed ? 0 :
                   s->failed || call->record_number == SIZE_MAX ? -1 : 1;
    sync_mutex_unlock(&s->lock);
    return rc;
}

static int compare_interactions(const void *a, const void *b) {
    const json_value_t *left = *(const json_value_t *const *)a;
    const json_value_t *right = *(const json_value_t *const *)b;
    return strcmp(json_get_string(left, "interaction_id"), json_get_string(right, "interaction_id"));
}

int room_customers_totals(room_customer_store *s, room_customer_totals *out) {
    /* Rows below committed never move or change before store shutdown.
       Copy only pointers, then sort off-lock to detect duplicate IDs without
       changing the history order. Never count an ambiguous journal. */
    sync_mutex_lock(&s->lock);
    const size_t count = s->committed;
    const bool unhealthy = s->failed || s->rejected;
    sync_mutex_unlock(&s->lock);
    if (unhealthy) return -1;
    room_customer_totals snapshot = {.calls = count};
    if (count) {
        const json_value_t **rows = malloc(count * sizeof(*rows));
        if (!rows) return -1;
        for (size_t i = 0; i < count; ++i) rows[i] = s->records[i];
        qsort(rows, count, sizeof(*rows), compare_interactions);
        for (size_t i = 0; i < count; ++i) {
            const json_value_t *r = rows[i];
            uint64_t wait, talk;
            if ((i && !compare_interactions(&rows[i - 1], &rows[i])) ||
                duration(r, "queue_ms", &wait) || duration(r, "talk_ms", &talk) ||
                wait > UINT64_C(9007199254740991) - snapshot.queue_ms ||
                talk > UINT64_C(9007199254740991) - snapshot.talk_ms) {
                free(rows);
                return -1;
            }
            const json_value_t *ticket = json_object_get(r, "ticket");
            if (ticket) {
                if (matches(ticket, "status", "resolved")) ++snapshot.tickets_resolved;
                else ++snapshot.tickets_open;
            }
            snapshot.queue_ms += wait;
            snapshot.talk_ms += talk;
            snapshot.sip += matches(r, "channel", "sip");
            snapshot.connected += !matches(r, "agent_id", "");
            snapshot.answered += matches(r, "outcome", "answered");
            snapshot.abandoned += matches(r, "outcome", "abandoned");
            snapshot.ivr += matches(r, "outcome", "ivr");
            snapshot.timeout += matches(r, "outcome", "timeout");
            snapshot.failed += matches(r, "outcome", "failed");
            snapshot.shutdown += matches(r, "outcome", "shutdown");
        }
        free(rows);
    }
    *out = snapshot;
    return 0;
}

static int copy_member(json_value_t *dst, const json_value_t *src, const char *key) {
    json_value_t *value = json_clone(json_object_get(src, key));
    if (value && json_object_add_checked(dst, key, value)) return 0;
    json_free(value);
    return -1;
}

char *room_customer_summary(room_customer_store *s, const room_interaction *call) {
    json_value_t *result = json_create_object(), *history = json_create_array();
    char *out = NULL;
    if (!result || !history || !json_object_set_string(result, "interaction_id", call->id) ||
        !json_object_set_string(result, "channel", call->channel) ||
        !json_object_set_string(result, "match", call->match)) goto done;
    if (call->profile) {
        if (copy_member(result, call->profile, "id") || copy_member(result, call->profile, "name") ||
            copy_member(result, call->profile, "tier") || copy_member(result, call->profile, "tickets"))
            goto done;
        sync_mutex_lock(&s->lock);
        const size_t committed = s->committed;
        sync_mutex_unlock(&s->lock);
        for (size_t i = committed; i && json_array_size(history) < HISTORY_LIMIT; --i) {
            const json_value_t *r = s->records[i - 1];
            if (!matches(r, "customer_id", customer_id(call))) continue;
            json_value_t *row = json_clone(r);
            if (!row || !json_array_add_checked(history, row)) {
                json_free(row);
                goto done;
            }
        }
    }
    if (!json_object_add_checked(result, "history", history)) goto done;
    history = NULL;
    out = json_serialize(result, NULL);
done:
    json_free(history);
    json_free(result);
    return out;
}
