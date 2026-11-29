// 《健身环大冒险》适配：pl:u（平台共享字体服务）后端。
//
// 游戏在启动字体系统时会通过 sm: 打开 "pl:u"，然后依次调用：
//   cmd 0 RequestLoad(type)                       请求加载 SharedFontType 0..5
//   cmd 1 GetLoadState(type)                      -> u32 1（Loaded）
//   cmd 2 GetSize(type)                           -> u32 明文字体字节数
//   cmd 3 GetSharedMemoryAddressOffset(type)      -> u32 字体在共享内存中的偏移（已跳过 8 字节头）
//   cmd 4 GetSharedMemoryNativeHandle()           -> 共享内存 copy handle
//   cmd 5/6 GetSharedFontInOrderOfPriority(lang)  -> 三组 u32 数组 + 已加载数量
//
// 共享内存布局与 yuzu / 硬件一致：6 个字体依次拼接，每个条目为
//   8 字节 BFTTF 头（大端：0x7f9a0218, 明文 TTF 长度）+ 明文 TrueType/OpenType 负载
// 这里刻意写成 key=0 的 BFTTF：头部的 key = word0 ^ 0x7f9a0218 = 0，所以负载不需要再异或，
// Address 指向 header+8 时游戏直接拿到一棵合法的 sfnt 字体树。
//
// 数据来源优先级：
//   1. <shared-fonts 同级>/fonts/<name>.ttf        （安装器第一部分生成，已解密）
//   2. <shared-fonts>/<序号>-<name>.bfttf          （安装器第一部分生成，key=0 规范 BFTTF）
//   3. 最小合法 TTF 占位字体                        （用户没有选择固件时保证头部/长度合法）
//
// 注意：Nintendo 固件里的原始 BFTTF 负载是“明文 TTF ^ 头密钥”；无论是旧的原始 BFTTF 还是
// 新的 key=0 文件，下面的 bfttf_decode() 都会先解密再放入共享内存，绝不把密文交给游戏。
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "ipc.h"
#include "ov.h"
#include "platform/platform.h"

#define PL_FONT_COUNT PL_SHARED_FONT_COUNT
#define PL_SHARED_MEM_SIZE PL_SHARED_FONT_MEM_SIZE   // 硬件 SharedFont 共享内存大小（17 MiB，yuzu 同值）
#define PL_BFTTF_MAGIC 0x7f9a0218u      // BFTTF 明文首字，也是 key=0 时的头 word0
#define PL_FONT_MAX_BYTES (48u << 20)   // 单个字体上限，防止损坏文件把内存吃光

// SharedFontType 0..5，名称必须与安装器和 runtime/ov_system.c 的 font_files[] 一致。
static const char *const pl_font_names[PL_FONT_COUNT] = {
    "standard", "chinese-simplified", "chinese-simplified-extension",
    "chinese-traditional", "korean", "nintendo-extension",
};

typedef struct {
    uint32_t offset;   // 共享内存中的明文 TTF 起点（跳过 8 字节头）
    uint32_t size;     // 明文 TTF 字节数
} PlFontRegion;

static PlatMutex g_font_lock = PLAT_MUTEX_INIT;
static uint8_t *g_font_mem;                    // 整个 0x1100000 字节共享内存
static uint64_t g_font_mem_size;
static PlFontRegion g_font_region[PL_FONT_COUNT];
static int g_font_loaded;
static uint8_t g_placeholder[512];             // 最小 TTF 占位字体（只构建一次）
static uint32_t g_placeholder_size;
static volatile int32_t g_priority_logged;     // 按优先级查询只打印一次，避免刷屏

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

// sfnt 文件头：TrueType 0x00010000 / OpenType "OTTO" / Apple "true"；字体集合 "ttcf" 不支持。
static int sfnt_ok(const uint8_t *p, uint32_t n) {
    if (n < 12) return 0;
    uint32_t tag = be32(p);
    return tag == 0x00010000u || tag == 0x4f54544fu || tag == 0x74727565u;
}

// 求和一个大端 u32 表（不足 4 字节按 0 补齐），用于 TTF 表目录和 head.checkSumAdjustment。
static uint32_t table_checksum(const uint8_t *p, uint32_t n) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t w = 0;
        for (unsigned j = 0; j < 4u; j++) w = (w << 8) | (i + j < n ? p[i + j] : 0);
        sum += w;
    }
    return sum;
}

// 构建一个最小但结构合法的 TrueType 字体：9 张必需表、1 个空字形（glyph 0）、0xFFFF -> glyph 0。
// 这样即使玩家没有固件，游戏拿到的也是“合法 sfnt + 非零长度”，不会因为空指针/非法头部崩溃。
// 返回字节数；cap 不足返回 0。布局固定为 364 字节，所有表按 4 字节对齐。
static uint32_t build_placeholder_ttf(uint8_t *b, uint32_t cap) {
    static const char tags[9][4] = {
        {'c', 'm', 'a', 'p'}, {'g', 'l', 'y', 'f'}, {'h', 'e', 'a', 'd'}, {'h', 'h', 'e', 'a'},
        {'h', 'm', 't', 'x'}, {'l', 'o', 'c', 'a'}, {'m', 'a', 'x', 'p'}, {'n', 'a', 'm', 'e'},
        {'p', 'o', 's', 't'},
    };
    // 表目录 12 + 9*16 = 156；之后是各表数据。glyf 长度为 0，与 head 共用起点。
    static const uint32_t offsets[9] = {156, 192, 192, 248, 284, 288, 292, 324, 332};
    static const uint32_t lengths[9] = {36, 0, 54, 36, 4, 4, 32, 6, 32};
    const uint32_t total = 364;

    if (cap < total) return 0;
    memset(b, 0, total);

    // sfnt offset table：numTables=9，searchRange=128，entrySelector=3，rangeShift=16。
    put32(b + 0, 0x00010000u);
    put16(b + 4, 9);
    put16(b + 6, 128);
    put16(b + 8, 3);
    put16(b + 10, 16);

    // cmap：一张 format 4 子表，只有一个 0xFFFF 段，映射到 glyph 0（.notdef）。
    uint8_t *cmap = b + 156;
    put16(cmap + 0, 0);              // version
    put16(cmap + 2, 1);              // numTables
    put16(cmap + 4, 3);              // platformID = Windows
    put16(cmap + 6, 1);              // encodingID = Unicode BMP
    put32(cmap + 8, 12);             // 子表偏移
    put16(cmap + 12, 4);             // format 4
    put16(cmap + 14, 24);            // 子表长度
    put16(cmap + 16, 0);             // language
    put16(cmap + 18, 2);             // segCountX2 = 1 段
    put16(cmap + 20, 2);             // searchRange
    put16(cmap + 22, 0);             // entrySelector
    put16(cmap + 24, 0);             // rangeShift
    put16(cmap + 26, 0xffff);        // endCode[0]
    put16(cmap + 28, 0);             // reservedPad
    put16(cmap + 30, 0xffff);        // startCode[0]
    put16(cmap + 32, 1);             // idDelta：0xFFFF + 1 -> glyph 0
    put16(cmap + 34, 0);             // idRangeOffset

    // head：54 字节；checkSumAdjustment 先写 0，最后再回填。
    uint8_t *head = b + 192;
    put32(head + 0, 0x00010000u);    // version
    put32(head + 4, 0x00010000u);    // fontRevision
    put32(head + 8, 0);              // checkSumAdjustment
    put32(head + 12, 0x5f0f3cf5u);   // magicNumber
    put16(head + 16, 0x000b);        // flags
    put16(head + 18, 1000);          // unitsPerEm
    // created/modified 留 0；xMin/yMin/xMax/yMax 都是 0（空字形）。
    put16(head + 44, 0);             // macStyle
    put16(head + 46, 8);             // lowestRecPPEM
    put16(head + 48, 2);             // fontDirectionHint
    put16(head + 50, 0);             // indexToLocFormat = short
    put16(head + 52, 0);             // glyphDataFormat

    // hhea：版本 1.0；ascender=800，descender=-200，numberOfHMetrics=1。
    uint8_t *hhea = b + 248;
    put32(hhea + 0, 0x00010000u);
    put16(hhea + 4, 800);
    put16(hhea + 6, 0xff38);         // descender = -200
    put16(hhea + 18, 1);             // caretSlopeRise
    put16(hhea + 34, 1);             // numberOfHMetrics

    // hmtx：1 个度量（advanceWidth=0, lsb=0），位于 284，长度 4。
    // loca：2 个 short 偏移（0, 0），位于 288，长度 4。
    // maxp：版本 1.0，numGlyphs=1，maxZones=2，位于 292，长度 32。
    uint8_t *maxp = b + 292;
    put32(maxp + 0, 0x00010000u);
    put16(maxp + 4, 1);
    put16(maxp + 14, 2);

    // name：format 0、0 条记录、stringOffset=6。
    uint8_t *name = b + 324;
    put16(name + 0, 0);
    put16(name + 2, 0);
    put16(name + 4, 6);

    // post：版本 3.0，其余字段为 0。
    put32(b + 332, 0x00030000u);

    // 写表目录；head 的 checksum 按 checkSumAdjustment=0 计算（规范如此）。
    for (unsigned i = 0; i < 9u; i++) {
        uint8_t *e = b + 12 + 16 * i;
        memcpy(e, tags[i], 4);
        put32(e + 4, table_checksum(b + offsets[i], lengths[i]));
        put32(e + 8, offsets[i]);
        put32(e + 12, lengths[i]);
    }
    // 全字体校验和减去当前值，写入 head.checkSumAdjustment。
    put32(head + 8, 0xb1b0afbau - table_checksum(b, total));
    return total;
}

// 把 BFTTF 解密成明文 TTF。原始固件文件和新安装器的 key=0 文件都适用：
//   key = word0 ^ 0x7f9a0218；size = word1 ^ key；负载按大端 4 字节密钥异或。
static int bfttf_decode(const uint8_t *raw, uint32_t n, uint8_t **out, uint32_t *out_size) {
    if (n < 12) return 0;
    uint32_t magic = be32(raw);
    uint32_t key = magic ^ PL_BFTTF_MAGIC;
    uint32_t size = be32(raw + 4) ^ key;
    if ((uint64_t)size + 8 != n || size < 12 || size > PL_FONT_MAX_BYTES) return 0;
    const uint8_t kb[4] = {(uint8_t)(key >> 24), (uint8_t)(key >> 16), (uint8_t)(key >> 8), (uint8_t)key};
    uint8_t *ttf = malloc(size);
    if (!ttf) return 0;
    for (uint32_t i = 0; i < size; i++) ttf[i] = raw[8 + i] ^ kb[i & 3];
    if (!sfnt_ok(ttf, size)) {
        free(ttf);
        return 0;
    }
    *out = ttf;
    *out_size = size;
    return 1;
}

// 读取一个字体并返回明文 TTF。owned=1 时调用方负责 free；owned=0 时返回静态占位字体。
static uint8_t *load_font_payload(unsigned index, uint32_t *size, int *owned, char *source, size_t source_cap) {
    char dir[PLAT_PATH_MAX], path[PLAT_PATH_MAX + 128];
    ov_shared_font_dir(dir, sizeof dir);

    // 1) 安装器生成的明文 TTF：<shared-fonts>/../fonts/<name>.ttf
    snprintf(path, sizeof path, "%s/../fonts/%s.ttf", dir, pl_font_names[index]);
    uint64_t n = 0;
    uint8_t *p = plat_file_read(path, &n);
    if (p) {
        if (n >= 12 && n <= PL_FONT_MAX_BYTES && sfnt_ok(p, (uint32_t)n)) {
            *size = (uint32_t)n;
            *owned = 1;
            snprintf(source, source_cap, "%s", path);
            return p;
        }
        rt_log("[HLE_WARN] pl:u: %s is not a usable TTF; trying the BFTTF copy", path);
        free(p);
    }

    // 2) 安装器生成的规范 BFTTF：<shared-fonts>/<序号>-<name>.bfttf
    snprintf(path, sizeof path, "%s/%u-%s.bfttf", dir, index, pl_font_names[index]);
    n = 0;
    p = plat_file_read(path, &n);
    if (p) {
        uint8_t *ttf = NULL;
        uint32_t ttf_size = 0;
        int ok = n >= 8 && n <= PL_FONT_MAX_BYTES && bfttf_decode(p, (uint32_t)n, &ttf, &ttf_size);
        free(p);
        if (ok) {
            *size = ttf_size;
            *owned = 1;
            snprintf(source, source_cap, "%s", path);
            return ttf;
        }
        rt_log("[HLE_WARN] pl:u: %s is not a usable BFTTF; using the placeholder font", path);
    }

    // 3) 占位字体：合法 sfnt，内容为空，只保证游戏不会因 0 长度/非法头部崩溃。
    if (!g_placeholder_size) g_placeholder_size = build_placeholder_ttf(g_placeholder, sizeof g_placeholder);
    if (!g_placeholder_size) rt_fatal("pl:u: cannot build the placeholder TTF");
    *size = g_placeholder_size;
    *owned = 0;
    snprintf(source, source_cap, "minimal placeholder TTF");
    return g_placeholder;
}

// 一次性把 6 个字体装入共享内存。调用时 g_font_lock 已持有。
static void load_all_fonts_locked(void) {
    if (g_font_loaded) return;

    uint8_t *payload[PL_FONT_COUNT] = {0};
    uint32_t sizes[PL_FONT_COUNT] = {0};
    int owned[PL_FONT_COUNT] = {0};
    char source[PL_FONT_COUNT][PLAT_PATH_MAX + 160];
    int found_any = 0;

    for (unsigned i = 0; i < PL_FONT_COUNT; i++) {
        payload[i] = load_font_payload(i, &sizes[i], &owned[i], source[i], sizeof source[i]);
        if (owned[i]) {
            found_any = 1;
            rt_log("[HLE_INFO] pl:u: font[%u] %s <- %s (%u bytes)", i, pl_font_names[i], source[i], sizes[i]);
        } else {
            rt_log("[HLE_WARN] pl:u: font[%u] (%s) not found or invalid; using minimal placeholder TTF", i,
                   pl_font_names[i]);
        }
    }
    if (!found_any) rt_log("[HLE_WARN] pl:u: shared-fonts not found; using minimal placeholder TTF");
    // 即使 6 个字体都找到了，后面的“放不下就换占位字体”分支也可能用到它，先确保已构建。
    if (!g_placeholder_size) g_placeholder_size = build_placeholder_ttf(g_placeholder, sizeof g_placeholder);
    if (!g_placeholder_size) rt_fatal("pl:u: cannot build the placeholder TTF");

    // 分配硬件固定大小（17 MiB）。mem_kernel_alloc 返回 guest 可见、已清零的页面。
    g_font_mem = mem_kernel_alloc(PL_SHARED_MEM_SIZE, 0x1000);
    g_font_mem_size = PL_SHARED_MEM_SIZE;

    uint32_t used = 0;
    for (unsigned i = 0; i < PL_FONT_COUNT; i++) {
        uint32_t need = 8 + sizes[i];
        if (!sizes[i] || (uint64_t)used + need > PL_SHARED_MEM_SIZE) {
            // 单个字体超出了硬件共享内存范围（或读取失败）：换成小占位字体，保证偏移不越界。
            if (owned[i]) free(payload[i]);
            payload[i] = g_placeholder;
            sizes[i] = g_placeholder_size;
            owned[i] = 0;
            need = 8 + sizes[i];
            rt_log("[HLE_WARN] pl:u: font[%u] does not fit in %#x bytes; using placeholder", i, PL_SHARED_MEM_SIZE);
        }
        if ((uint64_t)used + need > PL_SHARED_MEM_SIZE) {
            // 极端情况：连占位字体都放不下。返回 size=0 而不是越界偏移；游戏至少不会读坏地址。
            g_font_region[i].offset = 0;
            g_font_region[i].size = 0;
            rt_log("[HLE_WARN] pl:u: no room for font[%u]; reporting size 0", i);
            continue;
        }

        // key=0 的 BFTTF：word0=0x7f9a0218，word1=明文长度，随后是明文 TTF。
        put32(g_font_mem + used, PL_BFTTF_MAGIC);
        put32(g_font_mem + used + 4, sizes[i]);
        memcpy(g_font_mem + used + 8, payload[i], sizes[i]);
        g_font_region[i].offset = used + 8;
        g_font_region[i].size = sizes[i];
        used += need;
        if (owned[i]) free(payload[i]);
    }

    g_font_loaded = 1;
    rt_log("[HLE_INFO] pl:u: shared font image %#llx bytes at %#llx (%u used)",
           (unsigned long long)g_font_mem_size, (unsigned long long)(uintptr_t)g_font_mem, used);
}

static void ensure_fonts(void) {
    plat_mutex_lock(&g_font_lock);
    if (!g_font_loaded) load_all_fonts_locked();
    plat_mutex_unlock(&g_font_lock);
}

// ---- 给 runtime/ov_system.c 的 nn::pl::GetSharedFont* 覆盖使用 -----------------------------------
const uint8_t *pl_shared_font_memory(uint64_t *size) {
    ensure_fonts();
    if (size) *size = g_font_mem_size;
    return g_font_mem;
}

int pl_shared_font_region(unsigned type, uint32_t *offset, uint32_t *size) {
    if (type >= PL_FONT_COUNT) return 0;
    ensure_fonts();
    if (offset) *offset = g_font_region[type].offset;
    if (size) *size = g_font_region[type].size;
    return g_font_region[type].size != 0;
}

// OutCopyHandle<KSharedMemory>：每次调用都新建一个 KERN_TMEM 包装对象，指向同一块字体内存。
// 每个句柄有独立的 addr/size，ipc.c 的 map_transfer_memory 按句柄查表，因此不会和 hid 的
// 0x40000 共享内存互相覆盖。包装对象在客户端 CloseHandle 时由 ipc_handle_closed 释放。
uint32_t pl_shared_font_handle(void) {
    ensure_fonts();
    IpcTransferMemory *t = calloc(1, sizeof *t);
    if (!t) rt_fatal("pl:u: shared memory handle allocation");
    t->addr = (uint64_t)(uintptr_t)g_font_mem;
    t->size = g_font_mem_size;
    t->perm = 3;   // RW
    return kern_handle_new(KERN_TMEM, t);
}

// ---- 命令参数/输出辅助 -------------------------------------------------------------------------
static uint32_t arg_u32(const IpcRequest *rq, uint32_t off) {
    uint32_t v = 0;
    if (rq->data_size >= off + 4) memcpy(&v, rq->data + off, 4);
    return v;
}

static uint64_t arg_u64(const IpcRequest *rq, uint32_t off) {
    uint64_t v = 0;
    if (rq->data_size >= off + 8) memcpy(&v, rq->data + off, 8);
    return v;
}

// 输出缓冲区：与 yuzu 的 GetWriteBuffer 一致，优先 B 描述符，B 不存在时用 C。
// from_c 告诉调用方：写的是 CMIF 的 C（receive）缓冲区，需要在响应头里登记给客户端。
static const IpcBuffer *write_buffer(const IpcRequest *rq, unsigned index, int *from_c) {
    *from_c = 0;
    if (index < rq->nb && rq->b[index].size) return &rq->b[index];
    if (index < rq->nc) {
        *from_c = 1;
        return &rq->c[index];
    }
    return NULL;
}

static unsigned buffer_count(const IpcBuffer *b, unsigned total) {
    if (!b) return 0;
    uint64_t n = b->size / 4;
    return n < total ? (unsigned)n : total;
}

// 写入 n 个 u32；返回是否真的写了。C 缓冲区的登记由调用方完成（见对应命令）。
static int write_u32s(const IpcBuffer *b, const uint32_t *v, unsigned n, const char *what) {
    if (!b || !n) return 0;
    uint64_t bytes = (uint64_t)n * 4;
    if (bytes > b->size) bytes = b->size & ~3ull;
    if (!bytes) return 0;
    if (!plat_mem_readable(b->addr, bytes)) {
        rt_log("[HLE_WARN] pl:u: %s output buffer %#llx+%#llx is not readable", what,
               (unsigned long long)b->addr, (unsigned long long)bytes);
        return 0;
    }
    memcpy((void *)(uintptr_t)b->addr, v, (size_t)bytes);
    return 1;
}

// 语言优先级：标准字体始终第一，然后是对应语言字体，最后才是其余字体。
// LanguageCode 是 nn::settings::LanguageCode（4 字符字符串装在 u64 里）；不认识的编码回退到通用顺序。
static unsigned priority_order(uint64_t lang, uint8_t out[PL_FONT_COUNT]) {
    int used[PL_FONT_COUNT] = {0};
    unsigned n = 0;
#define ADD(t) do { if (!used[t]) { used[t] = 1; out[n++] = (uint8_t)(t); } } while (0)
    ADD(0);
    if (lang == 0x0000004e432d687aull) {          // "zh-CN"
        ADD(1);
        ADD(2);
    } else if (lang == 0x00000057542d687aull) {   // "zh-TW"
        ADD(3);
    } else if (lang == 0x0000000000006f6bull) {   // "ko"
        ADD(4);
    }
    ADD(5);
    for (unsigned t = 1; t < PL_FONT_COUNT; t++) ADD(t);
#undef ADD
    return n;
}

// ---- pl:u 命令处理 -----------------------------------------------------------------------------
void pl_server_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    (void)s;
    switch (rq->cmd) {
    case 0: {   // RequestLoad(SharedFontType type)
        uint32_t type = arg_u32(rq, 0);
        rt_log("[HLE_INFO] pl:u: RequestLoad(type=%u)", type);
        if (type >= PL_FONT_COUNT) {
            rt_log("[HLE_WARN] pl:u: RequestLoad: invalid SharedFontType %u; returning ResultSuccess", type);
            return;
        }
        ensure_fonts();
        rt_log("[HLE_INFO] pl:u: RequestLoad(type=%u) -> %u bytes", type, g_font_region[type].size);
        return;
    }
    case 1: {   // GetLoadState(type) -> u32 Loaded(1)
        uint32_t type = arg_u32(rq, 0);
        ensure_fonts();
        uint32_t state = 1;
        IPC_OUT(rs, state);
        rt_log("[HLE_INFO] pl:u: GetLoadState(type=%u) -> 1", type);
        return;
    }
    case 2: {   // GetSize(type) -> u32 明文字体字节数
        uint32_t type = arg_u32(rq, 0);
        uint32_t offset = 0, size = 0;
        if (!pl_shared_font_region(type, &offset, &size)) {
            rt_log("[HLE_WARN] pl:u: GetSize(%u): invalid type; returning 0", type);
        }
        IPC_OUT(rs, size);
        rt_log("[HLE_INFO] pl:u: GetSize(type=%u) -> %u", type, size);
        return;
    }
    case 3: {   // GetSharedMemoryAddressOffset(type) -> u32 偏移（已跳过 8 字节头）
        uint32_t type = arg_u32(rq, 0);
        uint32_t offset = 0, size = 0;
        if (!pl_shared_font_region(type, &offset, &size)) {
            rt_log("[HLE_WARN] pl:u: GetSharedMemoryAddressOffset(%u): invalid type; returning 0", type);
        }
        IPC_OUT(rs, offset);
        rt_log("[HLE_INFO] pl:u: GetSharedMemoryAddressOffset(type=%u) -> %u", type, offset);
        return;
    }
    case 4: {   // GetSharedMemoryNativeHandle() -> copy handle
        uint32_t h = pl_shared_font_handle();
        rs->copy[rs->ncopy++] = h;
        rt_log("[HLE_INFO] pl:u: GetSharedMemoryNativeHandle -> copy handle=%#x (%#llx+%#llx)", h,
               (unsigned long long)(uintptr_t)g_font_mem, (unsigned long long)g_font_mem_size);
        return;
    }
    case 5:     // GetSharedFontInOrderOfPriority(language_code)
    case 6: {   // GetSharedFontInOrderOfPriorityForSystem，布局相同
        uint64_t lang = arg_u64(rq, 0);
        ensure_fonts();
        uint8_t order[PL_FONT_COUNT];
        unsigned total = priority_order(lang, order);
        uint32_t codes[PL_FONT_COUNT], offsets[PL_FONT_COUNT], sizes[PL_FONT_COUNT];
        for (unsigned i = 0; i < total; i++) {
            unsigned t = order[i];
            codes[i] = t;
            offsets[i] = g_font_region[t].offset;
            sizes[i] = g_font_region[t].size;
        }
        int c0 = 0, c1 = 0, c2 = 0;
        const IpcBuffer *b0 = write_buffer(rq, 0, &c0), *b1 = write_buffer(rq, 1, &c1),
                        *b2 = write_buffer(rq, 2, &c2);
        unsigned n0 = buffer_count(b0, total), n1 = buffer_count(b1, total), n2 = buffer_count(b2, total);
        int w0 = write_u32s(b0, codes, n0, "font codes");
        int w1 = write_u32s(b1, offsets, n1, "font offsets");
        int w2 = write_u32s(b2, sizes, n2, "font sizes");
        // C（receive）缓冲区不像 B 那样由客户端预先知道写没写；与 audren/audio_mixer 一样登记到响应头。
        if (w0 && c0) rs->xout[rs->nxout++] = *b0;
        if (w1 && c1) rs->xout[rs->nxout++] = *b1;
        if (w2 && c2) rs->xout[rs->nxout++] = *b2;

        // 响应布局与 yuzu 一致：u8 LoadState::Done（占 1 个 32 位字）+ u32 数量。
        uint8_t out[8] = {1, 0, 0, 0};
        uint32_t count = n0;
        memcpy(out + 4, &count, sizeof count);
        ipc_out(rs, out, sizeof out);
        if (!plat_xchg32(&g_priority_logged, 1))
            rt_log("[HLE_INFO] pl:u: GetSharedFontInOrderOfPriority(lang=%#llx, cmd=%u) -> %u fonts",
                   (unsigned long long)lang, rq->cmd, total);
        return;
    }
    default:
        // 100+ 的授权/黑名单查询等不是启动必需：返回成功，避免可选命令打断字体初始化。
        rt_log("[HLE_WARN] pl:u: unimplemented cmd=%u (type %u, data %u bytes); returning ResultSuccess", rq->cmd,
               rq->type, rq->data_size);
        return;
    }
}
