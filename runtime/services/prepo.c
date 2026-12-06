// prepo:u: the game's play reports (a Switch keeps them to send to Nintendo; nothing is sent here). Each report goes
// into the log as one line - its event name and its fields (MessagePack, decoded) - because the game writes one as an
// online session ends, and its fields say why when nothing else does. Text that could be a name is left out.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"

typedef struct {
    const uint8_t *p, *end;
    char *out;
    size_t n, k;
    bool hide;  // (the value of a key that may hold a name)
} Mp;

static void put(Mp *m, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void put(Mp *m, const char *fmt, ...) {
    if (m->k + 1 >= m->n) return;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(m->out + m->k, m->n - m->k, fmt, ap);
    va_end(ap);
    if (r > 0) m->k = m->k + (size_t)r < m->n ? m->k + (size_t)r : m->n - 1;
}
static uint64_t be(Mp *m, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n && m->p < m->end; i++) v = v << 8 | *m->p++;
    return v;
}
static bool value(Mp *m, int depth, char *key, size_t keyn);
static void text(Mp *m, size_t len, char *key, size_t keyn) {
    if ((size_t)(m->end - m->p) < len) len = (size_t)(m->end - m->p);
    if (key) {  // (a map's key: kept to judge its value)
        size_t l = len < keyn - 1 ? len : keyn - 1;
        memcpy(key, m->p, l), key[l] = 0;
    }
    if (m->hide && !key) put(m, "(text)");
    else if (len > 40) put(m, "\"%.40s...\"", (const char *)m->p);
    else put(m, "\"%.*s\"", (int)len, (const char *)m->p);
    m->p += len;
}
static bool value(Mp *m, int depth, char *key, size_t keyn) {
    if (m->p >= m->end || depth > 6) return false;
    uint8_t t = *m->p++;
    if (t <= 0x7f) put(m, "%u", t);
    else if (t >= 0xe0) put(m, "%d", (int8_t)t);
    else if ((t & 0xe0) == 0xa0) text(m, t & 0x1f, key, keyn);
    else if ((t & 0xf0) == 0x80 || t == 0xde || t == 0xdf) {  // map
        uint64_t n = (t & 0xf0) == 0x80 ? (uint64_t)(t & 0x0f) : be(m, t == 0xde ? 2 : 4);
        put(m, "{");
        for (uint64_t i = 0; i < n && m->p < m->end; i++) {
            char k[48] = "";
            if (i) put(m, ", ");
            if (!value(m, depth + 1, k, sizeof k)) return false;
            put(m, ": ");
            bool was = m->hide;
            m->hide = strstr(k, "name") || strstr(k, "Name") || strstr(k, "nick") || strstr(k, "Nick");
            if (!value(m, depth + 1, NULL, 0)) return false;
            m->hide = was;
        }
        put(m, "}");
    } else if ((t & 0xf0) == 0x90 || t == 0xdc || t == 0xdd) {  // array
        uint64_t n = (t & 0xf0) == 0x90 ? (uint64_t)(t & 0x0f) : be(m, t == 0xdc ? 2 : 4);
        put(m, "[");
        for (uint64_t i = 0; i < n && m->p < m->end; i++) {
            if (i) put(m, ", ");
            if (!value(m, depth + 1, NULL, 0)) return false;
        }
        put(m, "]");
    } else switch (t) {
    case 0xc0: put(m, "nil"); break;
    case 0xc2: put(m, "false"); break;
    case 0xc3: put(m, "true"); break;
    case 0xcc: put(m, "%llu", (unsigned long long)be(m, 1)); break;
    case 0xcd: put(m, "%llu", (unsigned long long)be(m, 2)); break;
    case 0xce: put(m, "%llu", (unsigned long long)be(m, 4)); break;
    case 0xcf: put(m, "%#llx", (unsigned long long)be(m, 8)); break;
    case 0xd0: put(m, "%d", (int8_t)be(m, 1)); break;
    case 0xd1: put(m, "%d", (int16_t)be(m, 2)); break;
    case 0xd2: put(m, "%d", (int32_t)be(m, 4)); break;
    case 0xd3: put(m, "%lld", (long long)be(m, 8)); break;
    case 0xca: { uint32_t u = (uint32_t)be(m, 4); float f; memcpy(&f, &u, 4); put(m, "%g", f); break; }
    case 0xcb: { uint64_t u = be(m, 8); double d; memcpy(&d, &u, 8); put(m, "%g", d); break; }
    case 0xd9: text(m, (size_t)be(m, 1), key, keyn); break;
    case 0xda: text(m, (size_t)be(m, 2), key, keyn); break;
    case 0xdb: text(m, (size_t)be(m, 4), key, keyn); break;
    case 0xc4: case 0xc5: case 0xc6: {
        size_t n = (size_t)be(m, t == 0xc4 ? 1 : t == 0xc5 ? 2 : 4);
        put(m, "(%zu bytes)", n);
        m->p += n < (size_t)(m->end - m->p) ? n : (size_t)(m->end - m->p);
        break;
    }
    // extension types (fixext 1-16, ext 8/16/32: a type byte, then the bytes): ids and such, shown as their type
    case 0xd4: case 0xd5: case 0xd6: case 0xd7: case 0xd8: case 0xc7: case 0xc8: case 0xc9: {
        size_t n = t >= 0xd4 ? (size_t)1 << (t - 0xd4) : (size_t)be(m, t == 0xc7 ? 1 : t == 0xc8 ? 2 : 4);
        int8_t et = m->p < m->end ? (int8_t)*m->p++ : 0;
        put(m, "(ext %d, %zu bytes)", et, n);
        m->p += n < (size_t)(m->end - m->p) ? n : (size_t)(m->end - m->p);
        break;
    }
    default: put(m, "(type %#x)", t); return false;
    }
    return true;
}

// SaveReport (10100-10105: the event's name in an X buffer, the report in an A buffer; the user's in 10101/10103/10105)
SERVICE("prepo:u", prepo_u) {
    (void)s;
    resp->result = 0;
    resp_size(resp, 0x40);  // (zeroed outputs: GetSystemSessionId and the like)
    if (req->cmd < 10100 || req->cmd > 10105) return;
    static int nlog;
    if (nlog >= 60) return;
    if (nlog++ == 59) { LOG("[report] (60 play reports: no more logged this run)\n"); return; }
    char ev[48] = "?";
    if (req->nx && req->x[0].addr && req->x[0].size) {
        size_t l = req->x[0].size < sizeof ev - 1 ? (size_t)req->x[0].size : sizeof ev - 1;
        memcpy(ev, (const void *)(uintptr_t)req->x[0].addr, l), ev[l] = 0;
        ev[strcspn(ev, "\r\n")] = 0;
    }
    char out[1200] = "";
    if (req->na && req->a[0].addr && req->a[0].size) {
        Mp m = {(const uint8_t *)(uintptr_t)req->a[0].addr, (const uint8_t *)(uintptr_t)req->a[0].addr + req->a[0].size,
                out, sizeof out, 0, false};
        value(&m, 0, NULL, 0);
    }
    LOG("[report] the game's play report \"%s\": %s\n", ev, out);
}
