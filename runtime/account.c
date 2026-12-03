// 《健身环大冒险》多用户账号存储。
//
// 这个文件只做“用户是谁、头像在哪、谁是最后活跃用户”的持久化，不渲染界面、不碰 Vulkan：
//   - users.json  自己维护的一个很小的 JSON（解析器只覆盖本文件写出的结构，容忍字段顺序）；
//   - avatars/<uid>.png  头像统一存 PNG（预设头像也生成一张），游戏要 JPEG 时按需转换；
//   - account.uid  继续写原来的 16 字节二进制 Uid，旧运行时/存档路径逻辑不需要理解 JSON。
//
// 旧存档迁移规则（首次没有 users.json 时）：
//   1. 有 account.uid：直接采用其中的 Uid，用户名优先取系统显示名，失败用 "Local"；
//   2. 没有 account.uid 但 save/ 下有 32 个十六进制字符的目录：采用该目录名作为 Uid；
//   3. 两者都没有：交互启动阻塞在账号面板；非交互启动（--boot/--probe-*）自动建默认用户。
//
// 线程模型：所有函数可被 Guest 线程与 Present 线程调用。内部数据由 g_lock 保护；
// 头像解码/编码（WIC）在锁外进行，避免拖动头像时卡住 HLE 查询。
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "account.h"
#include "fs.h"
#include "host.h"
#include "platform/platform.h"

static const float kPresetColor[ACCOUNT_PRESET_COUNT][4] = {
    {0.20f, 0.55f, 0.95f, 1},   // 蓝
    {0.20f, 0.78f, 0.48f, 1},   // 绿
    {0.96f, 0.58f, 0.18f, 1},   // 橙
    {0.94f, 0.36f, 0.58f, 1},   // 粉
    {0.62f, 0.40f, 0.90f, 1},   // 紫
    {0.16f, 0.76f, 0.80f, 1},   // 青
    {0.90f, 0.30f, 0.26f, 1},   // 红
    {0.90f, 0.78f, 0.16f, 1},   // 黄
};

void account_store_preset_color(int preset, float rgba[4]) {
    if (preset < 0 || preset >= ACCOUNT_PRESET_COUNT) preset = 0;
    if (rgba) memcpy(rgba, kPresetColor[preset], 4 * sizeof(float));
}

// ============================================================================
// 通用小工具：UTF-8、动态字符串。
// ============================================================================

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 解一个 UTF-8 码点；返回消费的字节数，0 表示非法。不会读到 n 之外。
static int utf8_decode(const char *s, size_t n, uint32_t *cp) {
    if (!n) return 0;
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    int need;
    uint32_t v;
    if ((c & 0xE0) == 0xC0) { need = 1; v = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; }
    else return 0;
    if ((size_t)need + 1 > n) return 0;
    for (int i = 1; i <= need; i++) {
        unsigned char d = (unsigned char)s[i];
        if ((d & 0xC0) != 0x80) return 0;
        v = (v << 6) | (d & 0x3F);
    }
    // 拒绝过长编码与代理项。
    if ((need == 1 && v < 0x80) || (need == 2 && v < 0x800) || (need == 3 && v < 0x10000) ||
        (v >= 0xD800 && v <= 0xDFFF) || v > 0x10FFFF)
        return 0;
    *cp = v;
    return need + 1;
}

static int utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

// 把 name 变成合法的 Switch 昵称：去掉控制字符、修正非法 UTF-8、按 UTF-8 边界截到 32 字节。
static void sanitize_name(const char *in, char out[ACCOUNT_NAME_CAP]) {
    size_t used = 0;
    if (in) {
        const char *p = in;
        size_t n = strlen(in);
        while (n && used < ACCOUNT_NAME_BYTES) {
            uint32_t cp;
            int k = utf8_decode(p, n, &cp);
            if (!k) {   // 非法字节：用一个常见占位符替代，保证名字仍是合法 UTF-8
                cp = '?';
                k = 1;
            }
            p += k;
            n -= (size_t)k;
            if (cp < 0x20 || cp == 0x7F) continue;   // 换行/制表等一律不接受
            char enc[4];
            int m = utf8_encode(cp, enc);
            if (used + (size_t)m > ACCOUNT_NAME_BYTES) break;
            memcpy(out + used, enc, (size_t)m);
            used += (size_t)m;
        }
    }
    out[used] = 0;
    if (!used) snprintf(out, ACCOUNT_NAME_CAP, "%s", "Player");
}

static int uid_zero(const uint64_t uid[2]) { return !uid || (!uid[0] && !uid[1]); }

static void format_uid(const uint64_t uid[2], char out[33]) {
    snprintf(out, 33, "%016llx%016llx", (unsigned long long)uid[1], (unsigned long long)uid[0]);
}

static int parse_uid(const char *s, uint64_t out[2]) {
    if (!s || strlen(s) != 32) return 0;
    uint64_t h = 0, l = 0;
    for (int i = 0; i < 16; i++) {
        int v = hexval(s[i]);
        if (v < 0) return 0;
        h = (h << 4) | (uint64_t)v;
    }
    for (int i = 16; i < 32; i++) {
        int v = hexval(s[i]);
        if (v < 0) return 0;
        l = (l << 4) | (uint64_t)v;
    }
    if (!h && !l) return 0;
    out[0] = l;
    out[1] = h;
    return 1;
}

int account_store_uid_text(const uint64_t uid[2], char *out, size_t cap) {
    if (!uid || !out || cap < 33) return 0;
    format_uid(uid, out);
    return 1;
}

int account_store_uid_from_text(const char *text, uint64_t out[2]) {
    return text && out && parse_uid(text, out);
}

// ---- 动态字符串（JSON 序列化、解析用） ------------------------------------
typedef struct {
    char *p;
    size_t n, cap;
    int oom;
} Buf;

static void buf_reserve(Buf *b, size_t extra) {
    if (b->oom) return;
    if (b->n + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < b->n + extra + 1) cap *= 2;
    char *p = realloc(b->p, cap);
    if (!p) { b->oom = 1; return; }
    b->p = p;
    b->cap = cap;
}

static void buf_putc(Buf *b, char c) {
    buf_reserve(b, 1);
    if (!b->oom) b->p[b->n++] = c;
}

static void buf_add(Buf *b, const char *s, size_t n) {
    buf_reserve(b, n);
    if (!b->oom) { memcpy(b->p + b->n, s, n); b->n += n; }
}

static void buf_printf(Buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list aq;
    va_copy(aq, ap);
    int n = vsnprintf(NULL, 0, fmt, aq);
    va_end(aq);
    if (n < 0) { b->oom = 1; va_end(ap); return; }
    buf_reserve(b, (size_t)n);
    if (!b->oom) {
        vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        b->n += (size_t)n;
    }
    va_end(ap);
}

static char *buf_take(Buf *b) {
    if (b->oom) { free(b->p); b->p = NULL; b->n = b->cap = 0; return NULL; }
    if (!b->p) {
        char *s = malloc(1);
        if (s) s[0] = 0;
        return s;
    }
    b->p[b->n] = 0;
    char *p = b->p;
    b->p = NULL;
    b->n = b->cap = 0;
    return p;
}

// ============================================================================
// users.json：一个只认识本项目结构的递归下降解析器 + 写回。
// ============================================================================

enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

typedef struct JVal JVal;
struct JVal {
    int type;
    double num;
    char *str;
    JVal **items;
    char **keys;
    int n, cap;
};

static JVal *jnew(int type) {
    JVal *v = calloc(1, sizeof *v);
    if (v) v->type = type;
    return v;
}

static void jfree(JVal *v) {
    if (!v) return;
    free(v->str);
    for (int i = 0; i < v->n; i++) {
        jfree(v->items[i]);
        if (v->keys) free(v->keys[i]);
    }
    free(v->items);
    free(v->keys);
    free(v);
}

static void jskip(const char **pp) {
    while (**pp && (unsigned char)**pp <= 0x20) (*pp)++;
}

static int jstring(const char **pp, char **out) {
    const char *p = *pp;
    if (*p != '"') return 0;
    p++;
    Buf b = {0};
    while (*p && *p != '"') {
        unsigned char c = (unsigned char)*p++;
        if (c != '\\') { buf_putc(&b, (char)c); continue; }
        char e = *p++;
        switch (e) {
        case '"': buf_putc(&b, '"'); break;
        case '\\': buf_putc(&b, '\\'); break;
        case '/': buf_putc(&b, '/'); break;
        case 'b': buf_putc(&b, '\b'); break;
        case 'f': buf_putc(&b, '\f'); break;
        case 'n': buf_putc(&b, '\n'); break;
        case 'r': buf_putc(&b, '\r'); break;
        case 't': buf_putc(&b, '\t'); break;
        case 'u': {
            unsigned v = 0;
            for (int i = 0; i < 4; i++) {
                int h = hexval(*p);
                if (h < 0) { free(b.p); return 0; }
                v = (v << 4) | (unsigned)h;
                p++;
            }
            uint32_t cp = v;
            if (v >= 0xD800 && v <= 0xDBFF && p[0] == '\\' && p[1] == 'u') {
                unsigned lo = 0;
                int ok = 1;
                for (int i = 0; i < 4; i++) {
                    int h = hexval(p[2 + i]);
                    if (h < 0) { ok = 0; break; }
                    lo = (lo << 4) | (unsigned)h;
                }
                if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                    p += 6;
                }
            }
            if (cp >= 0xD800 && cp <= 0xDFFF) cp = '?';   // 落单的代理项不是合法 UTF-8
            char enc[4];
            int m = utf8_encode(cp, enc);
            buf_add(&b, enc, (size_t)m);
            break;
        }
        default: free(b.p); return 0;
        }
    }
    if (*p != '"') { free(b.p); return 0; }
    p++;
    *out = buf_take(&b);
    if (!*out && b.oom) return 0;
    *pp = p;
    return 1;
}

static JVal *jvalue(const char **pp, int depth);

static int jadd(JVal *v, char *key, JVal *item) {
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 8;
        JVal **items = realloc(v->items, (size_t)cap * sizeof *items);
        if (!items) return 0;
        v->items = items;
        if (v->type == J_OBJ) {
            char **keys = realloc(v->keys, (size_t)cap * sizeof *keys);
            if (!keys) return 0;
            v->keys = keys;
        }
        v->cap = cap;
    }
    v->items[v->n] = item;
    if (v->type == J_OBJ) v->keys[v->n] = key;
    v->n++;
    return 1;
}

static JVal *jvalue(const char **pp, int depth) {
    if (depth > 32) return NULL;
    jskip(pp);
    const char *p = *pp;
    if (*p == '{') {
        p++;
        JVal *v = jnew(J_OBJ);
        if (!v) return NULL;
        jskip(&p);
        if (*p == '}') { p++; *pp = p; return v; }
        for (;;) {
            jskip(&p);
            char *key = NULL;
            if (!jstring(&p, &key)) { jfree(v); return NULL; }
            jskip(&p);
            if (*p != ':') { free(key); jfree(v); return NULL; }
            p++;
            JVal *item = jvalue(&p, depth + 1);
            if (!item || !jadd(v, key, item)) { free(key); jfree(item); jfree(v); return NULL; }
            jskip(&p);
            if (*p == ',') { p++; continue; }
            if (*p == '}') { p++; break; }
            jfree(v);
            return NULL;
        }
        *pp = p;
        return v;
    }
    if (*p == '[') {
        p++;
        JVal *v = jnew(J_ARR);
        if (!v) return NULL;
        jskip(&p);
        if (*p == ']') { p++; *pp = p; return v; }
        for (;;) {
            JVal *item = jvalue(&p, depth + 1);
            if (!item || !jadd(v, NULL, item)) { jfree(item); jfree(v); return NULL; }
            jskip(&p);
            if (*p == ',') { p++; continue; }
            if (*p == ']') { p++; break; }
            jfree(v);
            return NULL;
        }
        *pp = p;
        return v;
    }
    if (*p == '"') {
        char *s = NULL;
        if (!jstring(&p, &s)) return NULL;
        JVal *v = jnew(J_STR);
        if (!v) { free(s); return NULL; }
        v->str = s;
        *pp = p;
        return v;
    }
    if (!strncmp(p, "true", 4)) { *pp = p + 4; JVal *v = jnew(J_BOOL); if (v) v->num = 1; return v; }
    if (!strncmp(p, "false", 5)) { *pp = p + 5; JVal *v = jnew(J_BOOL); return v; }
    if (!strncmp(p, "null", 4)) { *pp = p + 4; return jnew(J_NULL); }
    char *end = NULL;
    double d = strtod(p, &end);
    if (end == p) return NULL;
    JVal *v = jnew(J_NUM);
    if (v) v->num = d;
    *pp = end;
    return v;
}

static JVal *jget(const JVal *v, const char *key) {
    if (!v || v->type != J_OBJ) return NULL;
    for (int i = 0; i < v->n; i++)
        if (v->keys[i] && !strcmp(v->keys[i], key)) return v->items[i];
    return NULL;
}

static const char *jstr(const JVal *v) { return v && v->type == J_STR ? v->str : NULL; }

static void buf_json_string(Buf *b, const char *s) {
    buf_putc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': buf_add(b, "\\\"", 2); break;
        case '\\': buf_add(b, "\\\\", 2); break;
        case '\n': buf_add(b, "\\n", 2); break;
        case '\r': buf_add(b, "\\r", 2); break;
        case '\t': buf_add(b, "\\t", 2); break;
        default:
            if (*p < 0x20) buf_printf(b, "\\u%04x", *p);
            else buf_putc(b, (char)*p);
        }
    }
    buf_putc(b, '"');
}

// ============================================================================
// 存储状态
// ============================================================================

typedef struct {
    AccountUser user;
    int open_count;
} User;

static PlatMutex g_lock = PLAT_MUTEX_INIT;
static PlatCond g_gate = PLAT_COND_INIT;   // 首次无用户：面板创建后唤醒阻塞的 Guest 线程
static int g_initialized;
static User g_users[ACCOUNT_MAX_USERS];
static int g_nusers;
static int g_active = -1;
static unsigned g_version, g_avatar_version, g_font_version;

static char g_profile[1024];
static char g_users_path[1100];
static char g_uid_path[1100];
static char g_avatars_dir[1100];
static char g_save_root[1100];

// LoadProfileImage 的编码缓存：游戏可能在用户选择界面连续为每个用户取头像。
typedef struct {
    int used;
    uint64_t lo, hi;
    unsigned ver;
    uint8_t *data;
    size_t size;
} JpegCache;
static JpegCache g_jpeg[ACCOUNT_MAX_USERS];

static volatile int32_t g_interactive;

static void paths_locked(void) {
    if (!g_profile[0]) snprintf(g_profile, sizeof g_profile, "%s", rt_config()->profile);
    snprintf(g_users_path, sizeof g_users_path, "%s/users.json", g_profile);
    snprintf(g_uid_path, sizeof g_uid_path, "%s/account.uid", g_profile);
    snprintf(g_avatars_dir, sizeof g_avatars_dir, "%s/avatars", g_profile);
    snprintf(g_save_root, sizeof g_save_root, "%s/save", g_profile);
}

static void ensure_dir(const char *path) {
    plat_file_mkdir_p(path);
    if (!plat_dir_exists(path)) rt_log("[HLE_WARN] account: cannot create %s", path);
}

// 锁内调用：把当前全部用户写回 users.json，并把活跃用户写进 account.uid。
static int store_write_locked(void) {
    Buf b = {0};
    buf_printf(&b, "{\n  \"version\": 1,\n  \"last_user\": ");
    if (g_active >= 0 && g_active < g_nusers) {
        char hex[33];
        uint64_t uid[2] = {g_users[g_active].user.lo, g_users[g_active].user.hi};
        format_uid(uid, hex);
        buf_json_string(&b, hex);
    } else {
        buf_printf(&b, "null");
    }
    buf_printf(&b, ",\n  \"users\": [\n");
    for (int i = 0; i < g_nusers; i++) {
        char hex[33];
        uint64_t uid[2] = {g_users[i].user.lo, g_users[i].user.hi};
        format_uid(uid, hex);
        buf_printf(&b, "    {\"uid\": ");
        buf_json_string(&b, hex);
        buf_printf(&b, ", \"name\": ");
        buf_json_string(&b, g_users[i].user.name);
        if (g_users[i].user.custom)
            buf_printf(&b, ", \"avatar\": \"file\"}");
        else
            buf_printf(&b, ", \"avatar\": \"preset:%d\"}", g_users[i].user.preset);
        buf_printf(&b, "%s\n", i + 1 < g_nusers ? "," : "");
    }
    buf_printf(&b, "  ]\n}\n");
    char *text = buf_take(&b);
    int ok = 0;
    if (text) {
        ok = plat_file_write_atomic(g_users_path, text, strlen(text));
        free(text);
    }
    if (!ok) rt_log("[HLE_WARN] account: cannot write %s", g_users_path);

    if (g_active >= 0 && g_active < g_nusers) {
        uint64_t uid[2] = {g_users[g_active].user.lo, g_users[g_active].user.hi};
        if (!plat_file_write_atomic(g_uid_path, uid, sizeof uid))
            rt_log("[HLE_WARN] account: cannot write %s", g_uid_path);
    }
    return ok;
}

static int read_account_uid_locked(uint64_t out[2]) {
    if (plat_file_size(g_uid_path) != 16) return 0;
    uint64_t n = 0;
    uint8_t *p = plat_file_read(g_uid_path, &n);
    int ok = p && n == 16;
    if (ok) {
        memcpy(out, p, 16);
        ok = !uid_zero(out);
    }
    free(p);
    return ok;
}

static void versions_bump_locked(int font) {
    g_version++;
    g_avatar_version++;
    if (font) g_font_version++;
}

// 解析 users.json。返回成功加载的用户数；文件不存在或结构不认识时返回 0。
static int load_json_locked(void) {
    uint64_t size = 0;
    uint8_t *data = plat_file_read(g_users_path, &size);
    if (!data) return 0;
    if (size > 4 * 1024 * 1024) {
        rt_log("[HLE_WARN] account: %s is too large (%llu bytes); ignored", g_users_path,
               (unsigned long long)size);
        free(data);
        return 0;
    }
    const char *p = (const char *)data;
    JVal *root = jvalue(&p, 0);
    jskip(&p);
    int ok = root && root->type == J_OBJ && *p == 0;
    if (!ok) {
        rt_log("[HLE_WARN] account: %s is not valid JSON; it will be rebuilt on the next change", g_users_path);
        jfree(root);
        free(data);
        return 0;
    }
    int loaded = 0;
    JVal *arr = jget(root, "users");
    if (arr && arr->type == J_ARR) {
        for (int i = 0; i < arr->n && loaded < ACCOUNT_MAX_USERS; i++) {
            JVal *u = arr->items[i];
            const char *hex = jstr(jget(u, "uid"));
            uint64_t uid[2];
            if (!hex || !parse_uid(hex, uid)) continue;
            int dup = 0;
            for (int k = 0; k < loaded; k++)
                if (g_users[k].user.lo == uid[0] && g_users[k].user.hi == uid[1]) dup = 1;
            if (dup) continue;
            User *dst = &g_users[loaded];
            memset(dst, 0, sizeof *dst);
            dst->user.lo = uid[0];
            dst->user.hi = uid[1];
            sanitize_name(jstr(jget(u, "name")), dst->user.name);
            const char *av = jstr(jget(u, "avatar"));
            dst->user.preset = 0;
            dst->user.custom = 0;
            if (av && !strncmp(av, "preset:", 7)) {
                dst->user.preset = atoi(av + 7);
            } else if (av && !strcmp(av, "file")) {
                dst->user.custom = 1;
            }
            if (dst->user.preset < 0 || dst->user.preset >= ACCOUNT_PRESET_COUNT) dst->user.preset = 0;
            loaded++;
        }
    }
    g_nusers = loaded;
    g_active = -1;
    const char *last = jstr(jget(root, "last_user"));
    uint64_t last_uid[2];
    if (last && parse_uid(last, last_uid))
        for (int i = 0; i < g_nusers; i++)
            if (g_users[i].user.lo == last_uid[0] && g_users[i].user.hi == last_uid[1]) g_active = i;
    jfree(root);
    free(data);
    return loaded;
}

typedef struct {
    int found;
    int count;
    uint64_t uid[2];
} SaveScan;

static int scan_save_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    SaveScan *s = ctx;
    if (kind != PLAT_FS_DIR || strlen(name) != 32) return 1;
    uint64_t uid[2];
    if (!parse_uid(name, uid)) return 1;
    if (!s->found) {
        s->found = 1;
        s->uid[0] = uid[0];
        s->uid[1] = uid[1];
    }
    s->count++;
    return 1;
}

// 旧存档目录形如 save/<uid hi><uid lo>；取第一个用于迁移（多个时日志列出数量）。
static int scan_saves_locked(uint64_t out[2]) {
    if (!plat_dir_exists(g_save_root)) return 0;
    SaveScan s = {0};
    plat_fs_list(g_save_root, scan_save_cb, &s);
    if (!s.found) return 0;
    out[0] = s.uid[0];
    out[1] = s.uid[1];
    if (s.count > 1)
        rt_log("[HLE_INFO] account: %d save directories found without users.json; adopting the first", s.count);
    return 1;
}

static int find_index_locked(const uint64_t uid[2]) {
    if (!uid) return -1;
    for (int i = 0; i < g_nusers; i++)
        if (g_users[i].user.lo == uid[0] && g_users[i].user.hi == uid[1]) return i;
    return -1;
}

static int add_user_locked(const uint64_t uid[2], const char *name, int preset, int custom) {
    if (g_nusers >= ACCOUNT_MAX_USERS) return -1;
    User *u = &g_users[g_nusers];
    memset(u, 0, sizeof *u);
    u->user.lo = uid[0];
    u->user.hi = uid[1];
    sanitize_name(name, u->user.name);
    u->user.preset = preset >= 0 && preset < ACCOUNT_PRESET_COUNT ? preset : 0;
    u->user.custom = custom ? 1 : 0;
    return g_nusers++;
}

// 生成一个非零且不与现有用户/存档目录冲突的随机 Uid。
static int make_uid_locked(uint64_t out[2]) {
    for (int tries = 0; tries < 64; tries++) {
        if (!plat_random(out, 16)) return 0;
        if (uid_zero(out) || find_index_locked(out) >= 0) continue;
        char hex[33], path[1100];
        format_uid(out, hex);
        snprintf(path, sizeof path, "%s/%s", g_save_root, hex);
        if (plat_dir_exists(path)) continue;   // 旧存档目录仍占用这个 Uid
        return 1;
    }
    return 0;
}

static int system_name(char *out, size_t cap) {
    size_t n = plat_system_user_name(out, cap);
    if (!n) snprintf(out, cap, "%s", "Local");
    return 1;
}

static int save_avatar_png_for(const uint64_t uid[2], const uint8_t *rgba, int w, int h) {
    char path[1100];
    char hex[33];
    format_uid(uid, hex);
    snprintf(path, sizeof path, "%s/%s.png", g_avatars_dir, hex);
    if (!plat_image_save_png_rgba(path, rgba, w, h)) {
        rt_log("[HLE_WARN] account: cannot write avatar %s", path);
        return 0;
    }
    return 1;
}

// 生成预设头像像素（256x256）：纯色背景 + 白色健身环。返回 malloc 的 RGBA。
static uint8_t *preset_rgba(int preset, int size) {
    if (size <= 0) size = 256;
    float c[4];
    account_store_preset_color(preset, c);
    uint8_t *px = malloc((size_t)size * (size_t)size * 4);
    if (!px) return NULL;
    double half = size * 0.5;
    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            uint8_t *p = px + ((size_t)y * (size_t)size + (size_t)x) * 4;
            // 轻微纵向渐变，避免大块纯色显得像占位图。
            double t = (double)y / (double)(size > 1 ? size - 1 : 1);
            double shade = 1.10 - 0.20 * t;
            double v[3] = {255.0 * c[0] * shade, 255.0 * c[1] * shade, 255.0 * c[2] * shade};
            for (int k = 0; k < 3; k++) p[k] = (uint8_t)(v[k] > 255 ? 255 : v[k] < 0 ? 0 : v[k]);
            p[3] = 255;
            double dx = (x + 0.5 - half) / half;
            double dy = (y + 0.5 - half) / half;
            double d = dx * dx + dy * dy;
            // 健身环：外径 0.86，内径 0.66（归一化到半边长）。
            if (d > 0.66 * 0.66 && d < 0.86 * 0.86) {
                p[0] = (uint8_t)(p[0] * 0.18 + 255 * 0.82);
                p[1] = (uint8_t)(p[1] * 0.18 + 255 * 0.82);
                p[2] = (uint8_t)(p[2] * 0.18 + 255 * 0.82);
            }
        }
    }
    return px;
}

// ============================================================================
// 头像缩放 / 编码
// ============================================================================

static void sample4(const uint8_t *s, int sw, int sh, double x, double y, uint8_t out[4]) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x > sw - 1) x = sw - 1;
    if (y > sh - 1) y = sh - 1;
    int x0 = (int)x, y0 = (int)y;
    int x1 = x0 + 1 < sw ? x0 + 1 : x0;
    int y1 = y0 + 1 < sh ? y0 + 1 : y0;
    double fx = x - x0, fy = y - y0;
    const uint8_t *a = s + ((size_t)y0 * (size_t)sw + (size_t)x0) * 4;
    const uint8_t *b = s + ((size_t)y0 * (size_t)sw + (size_t)x1) * 4;
    const uint8_t *c = s + ((size_t)y1 * (size_t)sw + (size_t)x0) * 4;
    const uint8_t *d = s + ((size_t)y1 * (size_t)sw + (size_t)x1) * 4;
    for (int k = 0; k < 4; k++) {
        double top = a[k] * (1 - fx) + b[k] * fx;
        double bot = c[k] * (1 - fx) + d[k] * fx;
        out[k] = (uint8_t)(top * (1 - fy) + bot * fy + 0.5);
    }
}

int account_image_square_rgba(const uint8_t *src, int sw, int sh, uint8_t **out, int *out_w, int *out_h) {
    if (!src || !out || sw <= 0 || sh <= 0) return 0;
    int side = sw < sh ? sw : sh;
    enum { TARGET = 256 };
    uint8_t *dst = malloc((size_t)TARGET * TARGET * 4);
    if (!dst) return 0;
    double scale = (double)side / TARGET;
    double ox = (sw - side) * 0.5;
    double oy = (sh - side) * 0.5;
    for (int y = 0; y < TARGET; y++) {
        for (int x = 0; x < TARGET; x++) {
            double sx = ox + (x + 0.5) * scale - 0.5;
            double sy = oy + (y + 0.5) * scale - 0.5;
            sample4(src, sw, sh, sx, sy, dst + ((size_t)y * TARGET + (size_t)x) * 4);
        }
    }
    *out = dst;
    if (out_w) *out_w = TARGET;
    if (out_h) *out_h = TARGET;
    return 1;
}

static void avatar_path_for(const uint64_t uid[2], char *out, size_t cap) {
    char hex[33];
    format_uid(uid, hex);
    snprintf(out, cap, "%s/%s.png", g_avatars_dir, hex);
}

static int load_avatar_file(const uint64_t uid[2], uint8_t **px, int *w, int *h) {
    char path[1100];
    avatar_path_for(uid, path, sizeof path);
    return plat_image_load_rgba(path, px, w, h);
}

// ============================================================================
// 初始化 / 查询 / 修改
// ============================================================================

void account_store_set_profile(const char *dir) {
    plat_mutex_lock(&g_lock);
    if (g_initialized) {
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_WARN] account: profile changed after the account store was loaded; ignored");
        return;
    }
    snprintf(g_profile, sizeof g_profile, "%s", dir && *dir ? dir : rt_config()->profile);
    plat_mutex_unlock(&g_lock);
}

void account_store_set_interactive(int on) {
    __atomic_store_n(&g_interactive, on != 0, __ATOMIC_RELEASE);
}

int account_store_interactive(void) { return __atomic_load_n(&g_interactive, __ATOMIC_ACQUIRE); }

static void clear_jpeg_locked(void) {
    for (int i = 0; i < ACCOUNT_MAX_USERS; i++) {
        free(g_jpeg[i].data);
        memset(&g_jpeg[i], 0, sizeof g_jpeg[i]);
    }
}

static void init_locked(void) {
    if (g_initialized) return;
    paths_locked();
    ensure_dir(g_profile);
    ensure_dir(g_save_root);
    ensure_dir(g_avatars_dir);

    int loaded = load_json_locked();
    if (!loaded) {
        uint64_t uid[2];
        int have = read_account_uid_locked(uid);
        if (!have) have = scan_saves_locked(uid);
        if (have) {
            char name[128];
            system_name(name, sizeof name);
            int idx = add_user_locked(uid, name, 0, 0);
            if (idx >= 0) {
                g_active = idx;
                uint8_t *px = preset_rgba(0, 256);
                if (px) {
                    save_avatar_png_for(uid, px, 256, 256);
                    free(px);
                }
                rt_log("[HLE_INFO] account: migrated %s user %016llx%016llx as \"%s\"",
                       plat_file_exists(g_uid_path) ? "account.uid" : "save directory",
                       (unsigned long long)uid[1], (unsigned long long)uid[0], g_users[idx].user.name);
            }
        } else if (!account_store_interactive()) {
            // 无窗口/自动化运行：没有面板可等，直接建一个默认用户，沿用系统名。
            char name[128];
            system_name(name, sizeof name);
            uint64_t fresh[2];
            if (make_uid_locked(fresh) && add_user_locked(fresh, name, 0, 0) >= 0) {
                g_active = 0;
                uint8_t *px = preset_rgba(0, 256);
                if (px) {
                    save_avatar_png_for(fresh, px, 256, 256);
                    free(px);
                }
                rt_log("[HLE_INFO] account: non-interactive start created user %016llx%016llx (\"%s\")",
                       (unsigned long long)fresh[1], (unsigned long long)fresh[0], name);
            }
        }
    }

    if (g_nusers && g_active < 0) {
        // users.json 没有 last_user（或它指向已删除的用户）时，用 account.uid 兜底，再不行取第一个。
        uint64_t uid[2];
        if (read_account_uid_locked(uid)) {
            int idx = find_index_locked(uid);
            if (idx >= 0) g_active = idx;
        }
        if (g_active < 0) g_active = 0;
    }
    if (!g_nusers) g_active = -1;

    // 预设头像也要求落盘为 avatars/<uid>.png；旧 users.json 或手动拷来的档案可能缺这张图。
    for (int i = 0; i < g_nusers; i++) {
        if (g_users[i].user.custom) continue;
        char path[1100];
        avatar_path_for((uint64_t[]){g_users[i].user.lo, g_users[i].user.hi}, path, sizeof path);
        if (plat_file_exists(path)) continue;
        uint8_t *px = preset_rgba(g_users[i].user.preset, 256);
        if (px) {
            save_avatar_png_for((uint64_t[]){g_users[i].user.lo, g_users[i].user.hi}, px, 256, 256);
            free(px);
        }
    }

    g_version = g_avatar_version = g_font_version = 1;
    clear_jpeg_locked();
    g_initialized = 1;

    if (g_nusers) {
        store_write_locked();   // 同步 account.uid，并让 users.json 在首次迁移后立即存在
        char hex[33];
        uint64_t uid[2] = {g_users[g_active].user.lo, g_users[g_active].user.hi};
        format_uid(uid, hex);
        rt_log("[HLE_INFO] account: %d local user(s); active %s \"%s\"", g_nusers, hex,
               g_users[g_active].user.name);
    } else {
        rt_log("[HLE_INFO] account: no local user yet; %s", account_store_interactive()
                   ? "the account panel will ask for one before the game starts"
                   : "continuing with the game's account requests unanswered");
    }
}

int account_store_init(void) {
    plat_mutex_lock(&g_lock);
    init_locked();
    int n = g_nusers;
    plat_mutex_unlock(&g_lock);
    return n;
}

void account_store_wait_first_user(void) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    while (!g_nusers && account_store_interactive()) plat_cond_wait(&g_gate, &g_lock);
    plat_mutex_unlock(&g_lock);
}

int account_store_count(void) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int n = g_nusers;
    plat_mutex_unlock(&g_lock);
    return n;
}

int account_store_list(AccountUser *out, int max) {
    account_store_init();
    if (!out || max <= 0) return 0;
    plat_mutex_lock(&g_lock);
    int n = max < g_nusers ? max : g_nusers;
    for (int i = 0; i < n; i++) {
        out[i] = g_users[i].user;
        out[i].open_count = g_users[i].open_count;
    }
    plat_mutex_unlock(&g_lock);
    return n;
}

int account_store_find(const uint64_t uid[2], AccountUser *out) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    if (idx >= 0 && out) {
        *out = g_users[idx].user;
        out->open_count = g_users[idx].open_count;
    }
    plat_mutex_unlock(&g_lock);
    return idx >= 0;
}

int account_store_active(uint64_t uid[2]) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int ok = g_active >= 0 && g_active < g_nusers;
    if (ok && uid) {
        uid[0] = g_users[g_active].user.lo;
        uid[1] = g_users[g_active].user.hi;
    }
    plat_mutex_unlock(&g_lock);
    return ok;
}

int account_store_is_user(const uint64_t uid[2]) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int ok = find_index_locked(uid) >= 0;
    plat_mutex_unlock(&g_lock);
    return ok;
}

int account_store_is_open(const uint64_t uid[2]) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    int n = idx >= 0 ? g_users[idx].open_count : 0;
    plat_mutex_unlock(&g_lock);
    return n > 0;
}

int account_store_note_open(const uint64_t uid[2], int delta) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    if (idx >= 0) {
        g_users[idx].open_count += delta;
        if (g_users[idx].open_count < 0) g_users[idx].open_count = 0;
    }
    int n = idx >= 0 ? g_users[idx].open_count : 0;
    plat_mutex_unlock(&g_lock);
    return n;
}

int account_store_save_exists(const uint64_t uid[2]) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int exists = find_index_locked(uid) >= 0;
    plat_mutex_unlock(&g_lock);
    if (!exists) return 0;
    char hex[33], path[1100];
    format_uid(uid, hex);
    snprintf(path, sizeof path, "%s/%s", g_save_root, hex);
    return plat_dir_exists(path);
}

int account_store_set_active(const uint64_t uid[2]) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    int ok = idx >= 0;
    if (ok && idx != g_active) {
        g_active = idx;
        g_version++;
        store_write_locked();
        rt_log("[HLE_INFO] account: active user is now %016llx%016llx \"%s\"",
               (unsigned long long)g_users[idx].user.hi, (unsigned long long)g_users[idx].user.lo,
               g_users[idx].user.name);
    }
    plat_mutex_unlock(&g_lock);
    return ok;
}

int account_store_create(const char *name, int preset, const uint8_t *rgba, int w, int h, uint64_t out_uid[2]) {
    account_store_init();
    char clean[ACCOUNT_NAME_CAP];
    sanitize_name(name, clean);
    if (preset < 0 || preset >= ACCOUNT_PRESET_COUNT) preset = 0;

    plat_mutex_lock(&g_lock);
    if (g_nusers >= ACCOUNT_MAX_USERS) {
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_WARN] account: user limit %d reached", ACCOUNT_MAX_USERS);
        return 0;
    }
    uint64_t uid[2];
    if (!make_uid_locked(uid)) {
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_WARN] account: cannot generate a unique Uid");
        return 0;
    }
    plat_mutex_unlock(&g_lock);

    // 头像文件写入放在锁外；即使失败也保留用户，面板会现场用预设色合成。
    int custom = rgba && w > 0 && h > 0;
    if (custom) {
        uint8_t *sq = NULL;
        int sw = 0, sh = 0;
        if (account_image_square_rgba(rgba, w, h, &sq, &sw, &sh)) {
            save_avatar_png_for(uid, sq, sw, sh);
            free(sq);
        } else {
            custom = 0;
        }
    }
    if (!custom) {
        uint8_t *px = preset_rgba(preset, 256);
        if (px) {
            save_avatar_png_for(uid, px, 256, 256);
            free(px);
        }
    }

    plat_mutex_lock(&g_lock);
    if (g_nusers >= ACCOUNT_MAX_USERS || find_index_locked(uid) >= 0) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int idx = add_user_locked(uid, clean, preset, custom);
    if (idx < 0) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    g_active = idx;
    versions_bump_locked(1);
    clear_jpeg_locked();
    store_write_locked();
    if (out_uid) { out_uid[0] = uid[0]; out_uid[1] = uid[1]; }
    plat_cond_broadcast(&g_gate);   // 首次无用户启动：唤醒正在等待的 Guest 线程
    rt_log("[HLE_INFO] account: created user %016llx%016llx \"%s\" (avatar %s)", (unsigned long long)uid[1],
           (unsigned long long)uid[0], clean, custom ? "custom" : "preset");
    plat_mutex_unlock(&g_lock);
    return 1;
}

int account_store_update(const uint64_t uid[2], const char *name, int preset, int avatar_mode,
                         const uint8_t *rgba, int w, int h) {
    account_store_init();
    char clean[ACCOUNT_NAME_CAP];
    sanitize_name(name, clean);
    if (preset < 0 || preset >= ACCOUNT_PRESET_COUNT) preset = 0;

    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    int old_custom = idx >= 0 ? g_users[idx].user.custom : 0;
    plat_mutex_unlock(&g_lock);
    if (idx < 0) return 0;

    int custom = old_custom;
    if (avatar_mode == ACCOUNT_AVATAR_IMAGE && rgba && w > 0 && h > 0) {
        uint8_t *sq = NULL;
        int sw = 0, sh = 0;
        if (account_image_square_rgba(rgba, w, h, &sq, &sw, &sh)) {
            save_avatar_png_for(uid, sq, sw, sh);
            free(sq);
            custom = 1;
        }
    } else if (avatar_mode == ACCOUNT_AVATAR_PRESET) {
        uint8_t *px = preset_rgba(preset, 256);
        if (px) {
            save_avatar_png_for(uid, px, 256, 256);
            free(px);
        }
        custom = 0;
    }

    plat_mutex_lock(&g_lock);
    idx = find_index_locked(uid);
    if (idx < 0) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    snprintf(g_users[idx].user.name, sizeof g_users[idx].user.name, "%s", clean);
    g_users[idx].user.preset = preset;
    g_users[idx].user.custom = custom;
    versions_bump_locked(1);
    clear_jpeg_locked();
    store_write_locked();
    rt_log("[HLE_INFO] account: updated user %016llx%016llx \"%s\"", (unsigned long long)uid[1],
           (unsigned long long)uid[0], clean);
    plat_mutex_unlock(&g_lock);
    return 1;
}

// 递归删除目录的通用回调（先收集名字，再逐个删除；避免在目录遍历过程中改动目录）。
typedef struct {
    char **names;
    int n, cap;
} NameList;

static int name_list_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)kind;
    (void)size;
    NameList *l = ctx;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        char **p = realloc(l->names, (size_t)cap * sizeof *p);
        if (!p) return 0;
        l->names = p;
        l->cap = cap;
    }
    l->names[l->n] = strdup(name);
    if (!l->names[l->n]) return 0;
    l->n++;
    return 1;
}

static int remove_tree(const char *path) {
    int kind = plat_fs_kind(path);
    if (kind == PLAT_FS_MISSING) return 0;
    if (kind == PLAT_FS_FILE) return plat_fs_unlink(path) ? -1 : 0;
    int bad = 0;
    if (kind == PLAT_FS_DIR) {
        NameList ns = {0};
        plat_fs_list(path, name_list_cb, &ns);
        for (int i = 0; i < ns.n; i++) {
            char child[1100];
            snprintf(child, sizeof child, "%s/%s", path, ns.names[i]);
            bad |= remove_tree(child);
            free(ns.names[i]);
        }
        free(ns.names);
    }
    return bad | (plat_fs_rmdir(path) ? -1 : 0);
}

int account_store_delete(const uint64_t uid[2], int delete_save) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    if (idx < 0) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (g_nusers <= 1) {
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_WARN] account: refusing to delete the last user");
        return 0;
    }
    if (g_users[idx].open_count > 0 || idx == g_active) {
        plat_mutex_unlock(&g_lock);
        rt_log("[HLE_WARN] account: refusing to delete the open/active user \"%s\"", g_users[idx].user.name);
        return 0;
    }
    char name[ACCOUNT_NAME_CAP], hex[33], save_dir[1100];
    snprintf(name, sizeof name, "%s", g_users[idx].user.name);
    format_uid(uid, hex);
    snprintf(save_dir, sizeof save_dir, "%s/%s", g_save_root, hex);
    plat_mutex_unlock(&g_lock);

    if (delete_save) {
        fs_save_flush();   // 不把正在进行的 Commit 与删除目录交叉
        if (remove_tree(save_dir)) rt_log("[HLE_WARN] account: save data of %s was not fully deleted", hex);
        else if (plat_dir_exists(save_dir)) rt_log("[HLE_WARN] account: save directory %s still exists", save_dir);
    }
    char avatar[1100];
    avatar_path_for(uid, avatar, sizeof avatar);
    plat_file_delete(avatar);

    plat_mutex_lock(&g_lock);
    idx = find_index_locked(uid);
    if (idx < 0) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    for (int i = idx; i + 1 < g_nusers; i++) g_users[i] = g_users[i + 1];
    g_nusers--;
    if (g_active > idx) g_active--;
    if (g_active >= g_nusers) g_active = g_nusers - 1;
    versions_bump_locked(1);
    clear_jpeg_locked();
    store_write_locked();
    rt_log("[HLE_INFO] account: deleted user %s \"%s\"%s", hex, name, delete_save ? " with its save data" : "");
    plat_mutex_unlock(&g_lock);
    return 1;
}

// ============================================================================
// 头像读取 / JPEG 转换
// ============================================================================

int account_store_avatar_path(const uint64_t uid[2], char *out, size_t cap) {
    account_store_init();
    if (!account_store_is_user(uid) || !out) return 0;
    plat_mutex_lock(&g_lock);
    avatar_path_for(uid, out, cap);
    plat_mutex_unlock(&g_lock);
    return 1;
}

int account_store_avatar_rgba(const uint64_t uid[2], uint8_t **pixels, int *w, int *h) {
    if (!pixels) return 0;
    *pixels = NULL;
    account_store_init();
    plat_mutex_lock(&g_lock);
    int idx = find_index_locked(uid);
    int preset = idx >= 0 ? g_users[idx].user.preset : 0;
    int custom = idx >= 0 ? g_users[idx].user.custom : 0;
    plat_mutex_unlock(&g_lock);
    if (idx < 0) return 0;

    if (load_avatar_file(uid, pixels, w, h) && *pixels) return 1;
    if (custom) rt_log("[HLE_WARN] account: avatar PNG for %016llx%016llx is missing; using preset %d",
                       (unsigned long long)uid[1], (unsigned long long)uid[0], preset);
    uint8_t *px = preset_rgba(preset, 256);
    if (!px) return 0;
    *pixels = px;
    if (w) *w = 256;
    if (h) *h = 256;
    return 1;
}

static uint8_t *jpeg_cached_locked(const uint64_t uid[2], size_t *size) {
    for (int i = 0; i < ACCOUNT_MAX_USERS; i++)
        if (g_jpeg[i].used && g_jpeg[i].lo == uid[0] && g_jpeg[i].hi == uid[1] &&
            g_jpeg[i].ver == g_avatar_version) {
            uint8_t *p = malloc(g_jpeg[i].size ? g_jpeg[i].size : 1);
            if (!p) return NULL;
            memcpy(p, g_jpeg[i].data, g_jpeg[i].size);
            *size = g_jpeg[i].size;
            return p;
        }
    return NULL;
}

int account_store_avatar_jpeg(const uint64_t uid[2], uint8_t **out, size_t *size) {
    if (!out || !size) return 0;
    *out = NULL;
    *size = 0;
    account_store_init();
    plat_mutex_lock(&g_lock);
    uint8_t *cached = jpeg_cached_locked(uid, size);
    int idx = find_index_locked(uid);
    plat_mutex_unlock(&g_lock);
    if (cached) { *out = cached; return 1; }
    if (idx < 0) return 0;

    uint8_t *rgba = NULL;
    int w = 0, h = 0;
    if (!account_store_avatar_rgba(uid, &rgba, &w, &h)) return 0;
    uint8_t *jpeg = NULL;
    size_t n = 0;
    int ok = plat_image_encode_jpeg(rgba, w, h, &jpeg, &n) && jpeg && n;
    free(rgba);
    if (!ok) {
        free(jpeg);
        rt_log("[HLE_WARN] account: JPEG encoding failed for %016llx%016llx", (unsigned long long)uid[1],
               (unsigned long long)uid[0]);
        return 0;
    }

    plat_mutex_lock(&g_lock);
    unsigned ver = g_avatar_version;
    int slot = -1;
    for (int i = 0; i < ACCOUNT_MAX_USERS; i++) {
        if (g_jpeg[i].used && g_jpeg[i].lo == uid[0] && g_jpeg[i].hi == uid[1]) { slot = i; break; }
        if (slot < 0 && !g_jpeg[i].used) slot = i;
    }
    if (find_index_locked(uid) >= 0 && slot >= 0) {
        free(g_jpeg[slot].data);
        g_jpeg[slot].used = 1;
        g_jpeg[slot].lo = uid[0];
        g_jpeg[slot].hi = uid[1];
        g_jpeg[slot].ver = ver;
        g_jpeg[slot].data = malloc(n);
        if (g_jpeg[slot].data) {
            memcpy(g_jpeg[slot].data, jpeg, n);
            g_jpeg[slot].size = n;
        } else {
            g_jpeg[slot].used = 0;
        }
    }
    plat_mutex_unlock(&g_lock);
    *out = jpeg;
    *size = n;
    return 1;
}

// ============================================================================
// 版本号 / 字体文本
// ============================================================================

unsigned account_store_version(void) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    unsigned v = g_version;
    plat_mutex_unlock(&g_lock);
    return v;
}

unsigned account_store_avatar_version(void) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    unsigned v = g_avatar_version;
    plat_mutex_unlock(&g_lock);
    return v;
}

unsigned account_store_font_version(void) {
    account_store_init();
    plat_mutex_lock(&g_lock);
    unsigned v = g_font_version;
    plat_mutex_unlock(&g_lock);
    return v;
}

void account_store_font_text(char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    account_store_init();
    plat_mutex_lock(&g_lock);
    size_t used = 0;
    for (int i = 0; i < g_nusers && used + 1 < cap; i++) {
        const char *name = g_users[i].user.name;
        size_t n = strlen(name);
        if (used + n + 2 > cap) break;
        if (used) out[used++] = ' ';
        memcpy(out + used, name, n);
        used += n;
        out[used] = 0;
    }
    plat_mutex_unlock(&g_lock);
}
