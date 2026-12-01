// Adapted from MacNativeGames games/totk/runtime/ipc.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors). Message framing per libnx sf/hipc.h, cmif.h, tipc.h (ISC), read for the layout only.
// In-process Horizon IPC: SVCs 0x15, 0x1F, 0x21, 0x22, the sm: service manager
// and the service table. The SDK client code runs unchanged: requests are read from the calling thread's message
// buffer (TLR, or the user buffer of 0x22) and answered in place.
// 《健身环大冒险》适配：未注册的系统服务不再直接终止，而是得到 ipc_system.c 的通用安全存根
// （命令返回 ResultSuccess + 全零输出）；未识别的命令打印 [HLE_WARN] 后放行。只有 sm: 自身的
// 未实现控制命令仍会明确报错。Also --probe-ipc.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audren.h"
#include "host.h"
#include "ipc.h"
#include "platform/platform.h"

#define CMIF_IN_MAGIC 0x49434653u    // "SFCI"
#define CMIF_OUT_MAGIC 0x4f434653u   // "SFCO"
#define POINTER_BUFFER_SIZE 0x8000
#define R_INVALID_SIZE 0xCA01u
#define R_INVALID_ADDRESS 0xCC01u

enum { T_CLOSE = 2, T_REQUEST = 4, T_CONTROL = 5, T_REQUEST_CTX = 6, T_CONTROL_CTX = 7, T_TIPC_CLOSE = 15,
       T_TIPC_BASE = 16 };

// Services sm: hands out. 《健身环大冒险》适配：表中没有的名字由 sm_handler 创建通用
// system_stub_handler 会话，不再 named fatal；这里登记的是有专用后端或需要提前放行的服务。
static const struct { const char *name; IpcHandler handler; } services[] = {
    {"audren:u", audren_manager_handler},
    // 《健身环大冒险》适配：nn::hid::InitializeDebugPad 通过 sm: 打开 "hid"；
    // 后端在 ipc_hid.c（CreateAppletResource + IAppletResource::GetSharedMemoryHandle）。
    {"hid", hid_server_handler},
    // 共享字体：游戏经 "pl:u" 的 RequestLoad/GetSharedFontInOrderOfPriority 取系统字体；
    // 后端在 ipc_pl.c，共享内存 0x1100000 字节，与 hid 的 0x40000 是各自独立的 KERN_TMEM 对象。
    {"pl:u", pl_server_handler},
    // 《健身环大冒险》适配：Ring-Con 走 hidbus；心率/红外走 irs。
    // irs:sys / hid:sys 是同一批接口的系统别名，部分 SDK 版本会打开它们；用同一后端兜底。
    {"hidbus", hidbus_server_handler},
    {"irs", irs_server_handler},
    {"irs:sys", irs_server_handler},
    {"hid:sys", hid_server_handler},
    {"hid:dbg", hid_server_handler},

    // 《健身环大冒险》适配：系统闹钟/通知。游戏启动后第一件事是
    // nn::notification::ListAlarmSettings()，SDK 会打开 "notif:a"；notif:s 是系统别名。
    // 后端在 ipc_system.c：列表固定 0 条，注册得到 id 0，删除/更新/初始化直接成功。
    {"notif:a", notif_server_handler},
    {"notif:s", notif_server_handler},

    // 《健身环大冒险》适配：存档文件系统。游戏通过 nn::fs 的底层客户端打开 "fsp-srv"，
    // ConvertSessionToDomain 后调用 cmd=51 OpenSaveDataFileSystem；后端在 ipc_system.c，
    // 返回映射到 <profile>/save/<uid>/ 的 IFileSystem 域子对象。
    {"fsp-srv", fsp_server_handler},
    {"fsp:sys", fsp_server_handler},

    // 《健身环大冒险》适配：主菜单、运动模式、结算/排行榜常会探测的次要系统服务。
    // 这些后端统一使用 system_stub_handler：返回 ResultSuccess + 全零输出，
    // 未识别命令只打印 [HLE_WARN]，不会再因一个可选服务缺失而 rt_fatal 终止游戏。
    // 账号/网络/时间/截图/报告/性能模式等均按“离线、无数据”处理，与单机健身流程一致。
    {"bcat:u", system_stub_handler},
    {"bcat:s", system_stub_handler},
    {"acc:u0", system_stub_handler},
    {"acc:u1", system_stub_handler},
    {"friend:u", system_stub_handler},
    {"friend:s", system_stub_handler},
    {"prepo:u", system_stub_handler},
    {"prepo:s", system_stub_handler},
    {"caps:u", system_stub_handler},
    {"caps:su", system_stub_handler},
    {"caps:sc", system_stub_handler},
    {"time:u", system_stub_handler},
    {"time:s", system_stub_handler},
    {"set", system_stub_handler},
    {"set:sys", system_stub_handler},
    {"apm", system_stub_handler},
    {"apm:p", system_stub_handler},
    {"nifm:u", system_stub_handler},
    {"nifm:s", system_stub_handler},
};

static volatile int32_t g_live;
static volatile int64_t g_released, g_requests;
static _Thread_local const Cpu *t_req;   // guest context of the request being served

// 《健身环大冒险》适配：原项目只有 XC3_TRACE=ipc 才打印 IPC 命令与结果，而排查图形/网络初始化崩溃时
// 用户打开的是 XC3_TRACE=hle。这里让 hle 位也打开 IPC 追踪，保证 HLE ENTER/RETURN 与 sm:/IPC 日志
// 在同一个日志流里按时间顺序出现；单独设置 XC3_TRACE=ipc 仍然有效。
static int ipc_trace_enabled(void) { return (rt_trace & (RT_TRACE_IPC | RT_TRACE_HLE)) != 0; }

// sm: 的请求量很小（启动时 RegisterClient + 若干 GetServiceHandle），无论是否打开追踪都打印；
// 其他服务（例如 audren:u 的周期命令）只在 ipc/hle 追踪位打开时打印，避免默认日志被刷屏。
static int ipc_log_enabled(const IpcSession *s) { return ipc_trace_enabled() || !strcmp(s->name, "sm:"); }

long ipc_sessions_live(void) { return plat_cas32(&g_live, 0, 0); }
uint64_t ipc_sessions_released(void) { return (uint64_t)plat_cas64(&g_released, 0, 0); }

// ---- sessions
uint32_t ipc_session_new(const char *name, IpcHandler handler, void *state, void (*close)(void *state)) {
    IpcSession *s = calloc(1, sizeof *s);
    if (!s) rt_fatal("ipc: session allocation");
    // 指定字段初始化：IpcSession 现在还有 domain 状态字段，未列出的字段由 calloc 保持为 0。
    *s = (IpcSession){.name = name, .handler = handler, .state = state, .close = close, .refs = 1};
    plat_inc32(&g_live);
    return kern_handle_new(KERN_SESSION, s);
}

static uint32_t session_clone(IpcSession *s) {
    plat_inc32(&s->refs);
    return kern_handle_new(KERN_SESSION, s);
}

void ipc_handle_closed(int kind, void *obj) {
    if (kind == KERN_TMEM) {
        free(obj);
        return;
    }
    if (kind != KERN_SESSION) rt_fatal("ipc_handle_closed: handle kind %d", kind);
    IpcSession *s = obj;
    if (plat_dec32(&s->refs)) return;
    if (ipc_log_enabled(s)) rt_log("[HLE_IPC] %s session closed", s->name);
    if (s->close) s->close(s->state);
    // 《健身环大冒险》适配：父会话销毁时，关闭所有仍存活的 domain 子对象。
    // 这些子会话句柄只在服务端持有（客户端拿到的是 object_id），不主动关闭会泄漏。
    // 已经通过 CloseDomainObject 关闭的槽位为 0，跳过。
    for (unsigned i = 0; i < s->domain_child_count; i++) {
        uint32_t child = s->domain_children[i];
        if (!child) continue;
        s->domain_children[i] = 0;
        kern_handle_close(child);
    }
    free(s);
    plat_dec32(&g_live);
    plat_inc64(&g_released);
}

// ---- helpers for services
static int readable(uint64_t a, uint64_t n) { return plat_mem_readable(a, n); }

void ipc_backtrace(void) {
    const Cpu *c = t_req;
    if (!c) return;
    char d[160];
    rt_logf("  ipc request from %s\n", ldr_describe(c->x[30], d, sizeof d));
    uint64_t fp = c->x[29];
    for (int n = 0; n < 24 && fp && !(fp & 7) && readable(fp, 16); n++) {
        uint64_t next = LD64(fp), lr = LD64(fp + 8);
        rt_logf("  guest frame %2d: %s\n", n, ldr_describe(lr, d, sizeof d));
        if (next <= fp || next - fp > (64u << 20)) break;
        fp = next;
    }
}

void *ipc_guest(uint64_t addr, uint64_t size) {
    if ((!addr && size) || addr + size < addr || addr + size > RT_ADDRESS_LIMIT) {
        ipc_backtrace();
        rt_fatal("ipc: client buffer %#llx+%#llx", (unsigned long long)addr, (unsigned long long)size);
    }
    return (void *)(uintptr_t)addr;
}

const void *ipc_arg(const IpcRequest *rq, uint32_t off, uint32_t n) {
    if (off + n > rq->data_size) {
        ipc_backtrace();
        rt_fatal("ipc: command %u argument %u+%u beyond %u bytes", rq->cmd, off, n, rq->data_size);
    }
    return rq->data + off;
}

void ipc_out(IpcResponse *rs, const void *p, uint32_t n) {
    if (rs->data_size + n > sizeof rs->data) rt_fatal("ipc: response larger than %u bytes", (unsigned)sizeof rs->data);
    memcpy(rs->data + rs->data_size, p, n);
    rs->data_size += n;
}

void ipc_unimplemented(const IpcSession *s, const IpcRequest *rq) {
    fflush(stdout);
    rt_logf("[HLE_WARN] ipc: %s command %u (type %u, data %u bytes, x%u a%u b%u w%u c%u, copy %u move %u)\n",
            s->name, rq->cmd, rq->type, rq->data_size, rq->nx, rq->na, rq->nb, rq->nw, rq->nc, rq->ncopy, rq->nmove);
    ipc_backtrace();
    rt_fatal("ipc: %s command %u is not implemented", s->name, rq->cmd);
}

// ---- HIPC framing
static uint64_t static_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[0] >> 12) & 0xf) << 32) | ((uint64_t)((d[0] >> 6) & 0x3f) << 36);
}
static uint64_t buffer_addr(const uint32_t *d) {
    return d[1] | ((uint64_t)((d[2] >> 28) & 0xf) << 32) | ((uint64_t)((d[2] >> 2) & 0x3fffff) << 36);
}
static uint64_t buffer_size(const uint32_t *d) { return d[0] | ((uint64_t)((d[2] >> 24) & 0xf) << 32); }

static void parse(const uint32_t *m, IpcRequest *rq, const uint32_t **data_words, unsigned *ndata) {
    memset(rq, 0, sizeof *rq);
    rq->type = m[0] & 0xffff;
    rq->nx = (m[0] >> 16) & 0xf;
    rq->na = (m[0] >> 20) & 0xf;
    rq->nb = (m[0] >> 24) & 0xf;
    rq->nw = (m[0] >> 28) & 0xf;
    *ndata = m[1] & 0x3ff;
    unsigned recv_mode = (m[1] >> 10) & 0xf, special = m[1] >> 31;
    if (rq->nx > IPC_MAX_BUF || rq->na > IPC_MAX_BUF || rq->nb > IPC_MAX_BUF || rq->nw > IPC_MAX_BUF)
        rt_fatal("ipc: too many buffers (x%u a%u b%u w%u)", rq->nx, rq->na, rq->nb, rq->nw);
    const uint32_t *p = m + 2;
    if (special) {
        uint32_t h = *p++;
        rq->has_pid = h & 1;
        rq->ncopy = (h >> 1) & 0xf;
        rq->nmove = (h >> 5) & 0xf;
        if (rq->ncopy > 8 || rq->nmove > 8) rt_fatal("ipc: too many handles (copy %u move %u)", rq->ncopy, rq->nmove);
        if (rq->has_pid) {
            memcpy(&rq->pid, p, 8);
            p += 2;
        }
        for (unsigned i = 0; i < rq->ncopy; i++) rq->copy[i] = *p++;
        for (unsigned i = 0; i < rq->nmove; i++) rq->move[i] = *p++;
    }
    for (unsigned i = 0; i < rq->nx; i++, p += 2) rq->x[i] = (IpcBuffer){static_addr(p), p[0] >> 16, p[0] & 0x3f};
    IpcBuffer *lists[3] = {rq->a, rq->b, rq->w};
    unsigned counts[3] = {rq->na, rq->nb, rq->nw};
    for (unsigned k = 0; k < 3; k++)
        for (unsigned i = 0; i < counts[k]; i++, p += 3) lists[k][i] = (IpcBuffer){buffer_addr(p), buffer_size(p), i};
    *data_words = p;
    const uint32_t *recv = p + *ndata;
    rq->nc = recv_mode == 2 ? 1 : recv_mode > 2 ? recv_mode - 2 : 0;
    if (rq->nc > IPC_MAX_BUF) rt_fatal("ipc: %u receive buffers", rq->nc);
    for (unsigned i = 0; i < rq->nc; i++, recv += 2)
        rq->c[i] = (IpcBuffer){recv[0] | ((uint64_t)(recv[1] & 0xffff) << 32), recv[1] >> 16, i};
    if ((const uint8_t *)recv - (const uint8_t *)m > IPC_MSG_BYTES) rt_fatal("ipc: request exceeds the message buffer");
}

// 《健身环大冒险》适配：构建 HIPC/CMIF 响应。
//
// domain_out = 1 时，响应多一层 16 字节 CmifDomainOutHeader：
//   +0x00  u32 num_out_objects（本响应新产生的域对象数量）
//   +0x04  pad[3] = 0
// 之后才是标准 SFCO 头（16 字节）和数据；新域对象的 u32 object_id 追加在数据末尾。
// 这与 SDK 的 CmifDomainOutHeader + SFCO 解析顺序一致。
//
// 注意：域对象不走 HIPC handle descriptor；只有 rs->copy（事件/共享内存）和
// rs->real_moves 标记的真实会话句柄才写进 handle descriptor。
static void respond(uint32_t *m, int tipc, IpcSession *s, const IpcResponse *rs, int domain_out) {
    if (tipc) domain_out = 0;   // TIPC 没有 CMIF 域封装
    uint32_t out[IPC_MSG_BYTES / 4];
    memset(out, 0, sizeof out);

    // 非域响应：move[] 全是真实句柄。域响应：末尾 real_moves 个是真实句柄，
    // 前面的 move[] 要转换成 domain object_id。
    unsigned real_moves = domain_out ? rs->real_moves : rs->nmove;
    if (real_moves > rs->nmove) real_moves = rs->nmove;
    unsigned domain_moves = domain_out ? rs->nmove - real_moves : 0;
    if (domain_moves > IPC_MAX_DOMAIN_OBJECTS) domain_moves = IPC_MAX_DOMAIN_OBJECTS;

    unsigned special = rs->ncopy || real_moves;
    uint32_t *p = out + 2;
    if (special) {
        *p++ = (rs->ncopy << 1) | (real_moves << 5);
        for (unsigned i = 0; i < rs->ncopy; i++) *p++ = rs->copy[i];
        // 真实句柄在 move[] 的尾部（domain 对象从头部开始）。
        for (unsigned i = 0; i < real_moves; i++) *p++ = rs->move[domain_moves + i];
    }
    for (unsigned i = 0; i < rs->nxout; i++, p += 2) {
        uint64_t a = rs->xout[i].addr;
        p[0] = (rs->xout[i].index & 0x3f) | (uint32_t)(((a >> 36) & 0x3f) << 6) | (uint32_t)(((a >> 32) & 0xf) << 12) |
               (uint32_t)(rs->xout[i].size << 16);
        p[1] = (uint32_t)a;
    }

    uint8_t *words = (uint8_t *)p, *payload;
    unsigned header = tipc ? 4 : (domain_out ? 32 : 16);
    payload = tipc ? words : (uint8_t *)out + (((words - (uint8_t *)out) + 15) & ~15);

    // 把服务 handler 通过 rs->move 返回的子会话注册到父会话的域对象表，
    // 得到 2、3、... 的 object_id。句柄仍由服务端持有，客户端只拿到 id。
    uint32_t object_ids[IPC_MAX_DOMAIN_OBJECTS];
    unsigned n_ids = 0;
    if (domain_out) {
        for (unsigned i = 0; i < domain_moves; i++) {
            uint32_t h = rs->move[i];
            IpcSession *child = h ? kern_handle_get(h, KERN_SESSION) : NULL;
            if (!child) {
                rt_log("[HLE_WARN] ipc: %s domain move %u is not a session; object_id=0", s->name, i);
                object_ids[n_ids++] = 0;
                continue;
            }
            if (s->domain_child_count >= IPC_MAX_DOMAIN_OBJECTS) {
                rt_log("[HLE_WARN] ipc: %s domain object table full; object_id=0", s->name);
                object_ids[n_ids++] = 0;
                continue;
            }
            unsigned id = s->domain_child_count + 2;   // 1 固定是会话主对象
            s->domain_children[s->domain_child_count++] = h;
            object_ids[n_ids++] = id;
            rt_log("[HLE_IPC] %s: registered domain object handle=%#x -> object_id=%u", s->name, h, id);
        }
    }

    unsigned data_total = rs->data_size + n_ids * 4;
    unsigned used = (unsigned)(payload - words) + header + data_total;
    // CMIF 约定末尾带 16 字节对齐 padding；如果一次返回的域对象 id 超过 4 个（16 字节），
    // 再为 id 本身留出空间，保证 id 仍然位于 raw data 的最后，而不是和数据重叠。
    unsigned extra = 16;
    if (domain_out && n_ids * 4 > extra) extra = n_ids * 4 + 16;
    unsigned nwords = tipc ? (used + 3) / 4 : (used + extra + 3) / 4;   // CMIF keeps alignment slack like libnx
    // nwords 已经包含 words→payload 的对齐间隙，所以按 words 起算才是实际写入长度。
    if ((size_t)(words - (uint8_t *)out) + nwords * 4 > IPC_MSG_BYTES)
        rt_fatal("ipc: response exceeds the message buffer");
    if (tipc) {
        memcpy(payload, &rs->result, 4);
    } else if (domain_out) {
        uint32_t dh[4] = {n_ids, 0, 0, 0};   // CmifDomainOutHeader：num_out_objects + pad[3]
        memcpy(payload, dh, 16);
        uint32_t h[4] = {CMIF_OUT_MAGIC, 0, rs->result, 0};
        memcpy(payload + 16, h, 16);
    } else {
        uint32_t h[4] = {CMIF_OUT_MAGIC, 0, rs->result, 0};
        memcpy(payload, h, 16);
    }
    memcpy(payload + header, rs->data, rs->data_size);
    // domain 对象的 object_id 位于整个 raw data 的末尾（客户端从 data_size 末尾倒着读取 num_objects 个
    // u32）。SFCO 数据与 object_id 之间是 CMIF 约定的对齐填充（out 数组已全部清零）。
    // 注意：不能把 object_id 紧贴在 rs->data 后面再补 16 字节 padding，否则客户端会从 padding 里
    // 读到 0。这里按 nwords 的总长度把 id 放到最后 n_ids 个 u32。
    if (n_ids) {
        unsigned data_region = nwords * 4 - (unsigned)(payload - words);
        unsigned ids_off = data_region >= n_ids * 4 ? data_region - n_ids * 4 : 0;
        if (ids_off < header + rs->data_size)
            rt_fatal("ipc: domain object ids overlap response data (data %u, ids %u)", rs->data_size, n_ids);
        // 标准位置：raw data 的最后 num_objects 个 u32（Pineapple ResponseBuilder 的 domain_offset）。
        for (unsigned i = 0; i < n_ids; i++)
            memcpy(payload + ids_off + i * 4, &object_ids[i], 4);
        // 兼容位置：部分 SDK 的客户端直接读“SFCO 数据之后”的第一个 u32。两处写同一个 id，
        // 中间是清零的 CMIF padding，不会影响按末尾读取的客户端。
        unsigned immediate = header + rs->data_size;
        if (immediate + n_ids * 4 <= ids_off + n_ids * 4)
            for (unsigned i = 0; i < n_ids; i++)
                memcpy(payload + immediate + i * 4, &object_ids[i], 4);
    }
    out[0] = (rs->nxout & 0xf) << 16;
    out[1] = (nwords & 0x3ff) | (special ? 1u << 31 : 0);
    memcpy(m, out, IPC_MSG_BYTES);
}

// CMIF 控制命令（HIPC Message Type 5/7）。
//
// 《健身环大冒险》适配：游戏 SDK 会在 GetServiceHandle 之后调用
// ConvertSessionToDomain（控制命令 0），把普通会话变成 CMIF Domain 会话。
// 这里只做协议层转换；真正的域请求解析/响应封包在 dispatch()/respond() 中。
static void control(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: {   // ConvertCurrentObjectToDomain -> Out<u32> object_id
        if (s->is_domain) rt_log("[HLE_WARN] ipc: %s is already a domain; reusing object_id=1", s->name);
        s->is_domain = 1;
        // 主对象固定是 object_id = 1；子对象从 2 开始。
        uint32_t object_id = 1;
        IPC_OUT(rs, object_id);
        rt_log("[HLE_IPC] %s: ConvertCurrentObjectToDomain -> object_id=1", s->name);
        return;
    }
    case 3: {   // QueryPointerBufferSize
        uint16_t n = POINTER_BUFFER_SIZE;
        IPC_OUT(rs, n);
        return;
    }
    case 2: case 4: {   // CloneCurrentObject(Ex)：返回真实内核会话句柄，即使当前是 domain
        rs->move[rs->nmove++] = session_clone(s);
        // Clone 使用 ResponseBuilder::Flags::AlwaysMoveHandles：必须保持 HIPC move handle，
        // 不能在域响应里转换成 object_id。
        rs->real_moves = rs->nmove;
        return;
    }
    default:
        ipc_backtrace();
        rt_fatal("ipc: %s control command %u is not implemented", s->name, rq->cmd);
    }
}

static void dispatch(IpcSession *s, uint32_t *m) {
    IpcRequest rq;
    const uint32_t *words;
    unsigned ndata;
    parse(m, &rq, &words, &ndata);
    if (rq.type == T_CLOSE || rq.type == T_TIPC_CLOSE) return;
    plat_inc64(&g_requests);

    IpcResponse rs;
    memset(&rs, 0, sizeof rs);
    const int tipc = rq.type >= T_TIPC_BASE;
    const int is_control = rq.type == T_CONTROL || rq.type == T_CONTROL_CTX;
    int domain_out = 0;        // 本次响应是否要加 CmifDomainOutHeader
    int domain_send = 0;       // 域请求：SendMessage（word0 低 8 位 = 1）
    int domain_close = 0;      // 域请求：CloseVirtualHandle（word0 低 8 位 = 2）
    uint32_t domain_object_id = 0;

    const uint8_t *bytes = (const uint8_t *)words, *end = bytes + ndata * 4;
    if (tipc) {
        rq.cmd = rq.type - T_TIPC_BASE;
        rq.data = bytes;
        rq.data_size = (uint32_t)(end - bytes);
    } else if (rq.type == T_REQUEST || rq.type == T_REQUEST_CTX || is_control) {
        const uint8_t *payload = (const uint8_t *)m + (((bytes - (const uint8_t *)m) + 15) & ~15);
        if (payload + 16 > end) {
            ipc_backtrace();
            rt_fatal("ipc: %s: truncated CMIF header (%u data bytes)", s->name, ndata * 4);
        }
        uint32_t h[4];
        memcpy(h, payload, 16);

        // 《健身环大冒险》适配：只有普通 Request 才带 CmifDomainInHeader；Control 消息没有。
        // 会话被 ConvertCurrentObjectToDomain 转换后，payload 开头不再是 SFCI，而是：
        //   word0: command(u8) | input_object_count(u8) | data_size(u16)
        //   word1: object_id
        //   word2/3: padding
        // SendMessage 的 Domain 头之后才是真正的 SFCI；CloseVirtualHandle 则没有 SFCI。
        if (!is_control && s->is_domain && h[0] != CMIF_IN_MAGIC) {
            unsigned dcmd = h[0] & 0xff;              // 标准布局：1 = SendMessage, 2 = CloseVirtualHandle
            unsigned nin = (h[0] >> 8) & 0xff;         // 标准布局：bits 8-15 = 输入对象 id 数量
            domain_object_id = h[1];

            // 兼容性检测：部分 SDK 头文件把 CmifDomainInHeader 描述成
            //   u8 num_in_objects; u8 pad; u16 data_size; u32 object_id; u64 pad
            // 即低 8 位不是 command 而是 num_in_objects。真正的 SendMessage 在 16 字节后
            // 一定会出现 SFCI 魔数，因此先检查它；只要 payload+16 是 SFCI，就按 SendMessage
            // 解析，不依赖低 8 位的具体含义。
            uint32_t sh[4] = {0, 0, 0, 0};
            int has_sfci = 0;
            if (payload + 32 <= end) {
                memcpy(sh, payload + 16, 16);
                has_sfci = sh[0] == CMIF_IN_MAGIC;
            }
            if (dcmd == 1 || (dcmd == 0 && has_sfci)) {   // SendMessage
                if (!has_sfci) {
                    ipc_backtrace();
                    rt_fatal("ipc: %s: domain SendMessage without SFCI", s->name);
                }
                // 标准布局 nin 在 bits 8-15；兼容布局 nin 在低 8 位。
                unsigned in_count = dcmd == 1 ? nin : (h[0] & 0xff);
                rq.cmd = sh[2];
                rq.data = payload + 32;
                size_t avail = (size_t)(end - (payload + 32));
                size_t in_ids = (size_t)in_count * 4;   // 输入域对象 id 数组在原始数据尾部
                rq.data_size = avail > in_ids ? (uint32_t)(avail - in_ids) : 0;
                domain_send = 1;
                domain_out = 1;
            } else if (dcmd == 2) {   // CloseVirtualHandle
                rq.cmd = 0;
                rq.data = NULL;
                rq.data_size = 0;
                domain_close = 1;
                domain_out = 1;
            } else {
                rt_log("[HLE_WARN] ipc: %s: unknown domain command %u (word0=%#x)", s->name, dcmd, h[0]);
                rq.cmd = 0;
                rq.data = NULL;
                rq.data_size = 0;
                domain_out = 1;   // 仍然按域响应封包，避免客户端解析错位
            }
        } else {
            // 普通 CMIF 请求（或者 domain 会话上不带域头的请求）
            if (h[0] != CMIF_IN_MAGIC) {
                ipc_backtrace();
                rt_fatal("ipc: %s: CMIF magic %#x", s->name, h[0]);
            }
            rq.cmd = h[2];
            rq.data = payload + 16;
            rq.data_size = payload + 16 <= end ? (uint32_t)(end - payload - 16) : 0;
        }
    } else {
        fflush(stdout);
        rt_logf("ipc: %s message type %u:", s->name, rq.type);
        for (unsigned i = 0; i < 16; i++) rt_logf(" %08x", m[i]);
        rt_log_raw("\n", 1);
        ipc_backtrace();
        rt_fatal("ipc: %s message type %u is not implemented", s->name, rq.type);
    }

    // 《健身环大冒险》适配：域请求/关闭只打印前 32 条，默认日志里也能直接看到
    // 实际 object_id 与 cmd，不必再打开 XC3_TRACE=ipc。
    if (domain_send || domain_close) {
        static volatile int32_t domain_logs = 32;
        if (plat_xadd32(&domain_logs, -1) > 0)
            rt_log("[HLE_IPC] %s: %s domain object_id=%u cmd=%u (type %u, data %u bytes)", s->name,
                   domain_close ? "CloseDomainObject" : "domain request", domain_object_id, rq.cmd,
                   rq.type, rq.data_size);
    }

    // 选择域请求的目标对象：object_id 1 = 会话主对象，2.. = 子会话。
    IpcSession *target = s;
    int target_ok = 1;
    if (domain_send) {
        if (domain_object_id == 1) {
            target = s;
        } else if (domain_object_id >= 2 && domain_object_id - 2 < s->domain_child_count) {
            uint32_t child_handle = s->domain_children[domain_object_id - 2];
            target = child_handle ? kern_handle_get(child_handle, KERN_SESSION) : NULL;
            if (!target) {
                rt_log("[HLE_WARN] ipc: %s: domain object_id=%u is closed; returning success",
                       s->name, domain_object_id);
                target_ok = 0;
            }
        } else {
            rt_log("[HLE_WARN] ipc: %s: invalid domain object_id=%u; returning success",
                   s->name, domain_object_id);
            target_ok = 0;
        }
    }

    if (ipc_log_enabled(s)) {
        char d[160];
        // 请求入口日志：即使 handler 内部 fatal 或崩溃，也能看到最后一条发往哪个服务、哪个命令号。
        if (domain_send || domain_close)
            rt_log("[HLE_IPC] %s <- %s domain object_id=%u cmd=%u (type %u, data %u bytes) from %s", s->name,
                   is_control ? "control" : "cmd", domain_object_id, rq.cmd, rq.type, rq.data_size,
                   t_req ? ldr_describe(t_req->x[30], d, sizeof d) : "host");
        else
            rt_log("[HLE_IPC] %s <- %s cmd=%u (type %u, data %u bytes) from %s", s->name,
                   tipc ? "tipc" : is_control ? "control" : "cmd", rq.cmd, rq.type, rq.data_size,
                   t_req ? ldr_describe(t_req->x[30], d, sizeof d) : "host");
    }

    if (is_control) {
        control(s, &rq, &rs);
    } else if (domain_close) {
        // 域 CloseVirtualHandle：释放指定 object_id 的子会话句柄。
        if (domain_object_id >= 2 && domain_object_id - 2 < s->domain_child_count) {
            unsigned idx = domain_object_id - 2;
            uint32_t child = s->domain_children[idx];
            if (child) {
                s->domain_children[idx] = 0;
                kern_handle_close(child);
                rt_log("[HLE_IPC] %s: CloseDomainObject object_id=%u -> 0", s->name, domain_object_id);
            } else {
                rt_log("[HLE_WARN] ipc: %s: CloseDomainObject object_id=%u is already closed",
                       s->name, domain_object_id);
            }
        } else {
            rt_log("[HLE_WARN] ipc: %s: CloseDomainObject invalid object_id=%u",
                   s->name, domain_object_id);
        }
    } else if (target_ok) {
        target->handler(target, &rq, &rs);
    }

    if (ipc_log_enabled(s)) {
        char d[160];
        // 关键排查日志：服务名、请求类型、命令号与最终 Result 在同一行，崩溃前最后一条 IPC 一目了然。
        rt_log("[HLE_IPC] %s %s cmd=%u -> result=%#x (copy %u move %u real %u) from %s", s->name,
               tipc ? "tipc" : is_control ? "control" : "cmd", rq.cmd,
               rs.result, rs.ncopy, rs.nmove, rs.real_moves,
               t_req ? ldr_describe(t_req->x[30], d, sizeof d) : "host");
    }
    respond(m, tipc, s, &rs, domain_out);
}

// 通用服务会话在关闭时释放 strdup 出来的服务名。
static void free_name(void *p) { free(p); }

// 《健身环大冒险》适配：游戏第一次请求 "hidbus" 服务时打印 Guest 调用链。
//
// gen/main 里的 lifted 代码不保留 NSO 符号名，无法静态搜索 hidbus；但这条链会给出
//   sm::GetServiceHandle <- sdk 的 hidbus 客户端 <- 游戏初始化 hidbus 的入口
// 每一层的 main+/sdk+ 返回地址。拿到这些地址后即可回到 gen/main 读入口函数的前置
// 条件（Joy-Con 连接状态 / Npad 样式 / 场景状态机标志），定位“健身环检测界面”的门控。
//
// 只打印一次。帧指针链与 kernel.c 的 kern_backtrace 使用同一约定：帧内存 [fp] = 上一帧
// 的 fp、[fp+8] = 返回地址 LR；每一步都先用 plat_mem_readable 检查再读。
static void log_hidbus_caller(void) {
    static volatile int32_t logged;
    if (plat_xchg32(&logged, 1)) return;
    const Cpu *c = t_req;
    rt_log("[HLE_INFO] hidbus: first GetServiceHandle(\"hidbus\"); guest frame chain (inner -> outer):");
    if (!c) return;
    uint64_t fp = c->x[29];
    char d[160];
    for (int n = 0; n < 20 && fp && !(fp & 7) && plat_mem_readable(fp, 16); n++) {
        uint64_t next = 0, lr = 0;
        memcpy(&next, (const void *)(uintptr_t)fp, 8);
        memcpy(&lr, (const void *)(uintptr_t)(fp + 8), 8);
        if (!lr) break;
        rt_log("[HLE_INFO] hidbus:   frame %2d %s", n, ldr_describe(lr, d, sizeof d));
        if (next <= fp || next - fp > (16u << 20)) break;
        fp = next;
    }
}

// ---- sm: service manager (CMIF, and TIPC as the SDK's sm client speaks it since 12.0.0)
static void sm_handler(IpcSession *s, const IpcRequest *rq, IpcResponse *rs) {
    switch (rq->cmd) {
    case 0: return;   // RegisterClient / Initialize (pid)
    case 1: {         // GetServiceHandle(name)
        char name[9] = {0};
        memcpy(name, ipc_arg(rq, 0, 8), 8);
        // 无论是否打开 XC3_TRACE，sm: 的服务名都打印：启动阶段数量很少，且这是“游戏接下来要访问哪个服务”
        // 最直接的证据。命令号与结果是 dispatch() 的 [HLE_IPC] 行。
        rt_log("[HLE_IPC] sm::GetServiceHandle(\"%s\")", name);
        // 《健身环大冒险》适配：Ring-Con 的 hidbus 服务第一次被请求时，把游戏侧调用链
        // 打印出来（见 log_hidbus_caller），用于定位健身环检测界面的入口函数和门控条件。
        if (!strcmp(name, "hidbus")) log_hidbus_caller();
        for (unsigned i = 0; i < sizeof services / sizeof *services; i++)
            if (!strcmp(services[i].name, name)) {
                uint32_t handle = ipc_session_new(services[i].name, services[i].handler, NULL, NULL);
                rs->move[rs->nmove++] = handle;
                // 服务句柄是真正的内核会话，即使 sm: 被转换成域也必须走 HIPC move handle。
                rs->real_moves = rs->nmove;
                rt_log("[HLE_IPC] sm::GetServiceHandle(\"%s\") -> handle=%#x", services[i].name, handle);
                return;
            }
        // 《健身环大冒险》适配：未注册的服务也绝不直接 rt_fatal。
        // 游戏主菜单/运动模式会按需探测大量可选系统服务（账号、网络、截图、时间、性能模式等），
        // 只要有一个没登记就终止会让流程永远无法推进。这里创建一个通用安全存根会话：
        //   - 任何命令都返回 ResultSuccess；
        //   - 输出缓冲区全零（dispatch 已清零），可选查询得到“空列表/无数据”；
        //   - 未识别命令由 system_stub_handler 打印 [HLE_WARN]，但不会中断。
        // 名称原本是 sm_handler 的栈缓冲，而会话生命周期更长，所以必须 strdup 一份。
        char *copy = strdup(name);
        if (!copy) rt_fatal("sm: service name allocation");
        uint32_t handle = ipc_session_new(copy, system_stub_handler, copy, free_name);
        rs->move[rs->nmove++] = handle;
        // 同上：GetServiceHandle 返回的是真实内核会话句柄。
        rs->real_moves = rs->nmove;
        rt_log("[HLE_WARN] sm: service \"%s\" is not registered; using generic safe stub "
               "(commands return 0), handle=%#x", name, handle);
        return;
    }
    default: ipc_unimplemented(s, rq);
    }
}

// 《健身环大冒险》适配：hid 的 IAppletResource::GetSharedMemoryHandle 返回共享内存句柄后，
// 客户端会用 svcMapSharedMemory(0x13) 或 svcMapTransferMemory(0x51) 把它映射到自己的地址空间。
// 这里的 KERN_TMEM 对象已经指向 mem_kernel_alloc 分配的 guest 可见缓冲区；映射时把内容复制到
// 客户端请求的地址（本项目没有真正的物理页别名，所以复制后 guest 和服务端各有一份副本）。
//
// 关键：HID 的 SDK 客户端在映射之后会自己往这块内存写初始化数据（包括把 Npad 的 style_tag
// 清零），之后它的 GetNpadStyleSet 只读客户端这份副本。服务端如果继续写源缓冲区，SDK 永远
// 看不到。因此复制完成后调用 on_map 回调，让 hid 后端把 g_hid.shared 切到客户端地址；之后
// 服务端的所有读写都落在 SDK/guest 真正看到的那份内存上。
static uint32_t map_transfer_memory(uint64_t handle, uint64_t addr, uint64_t size) {
    IpcTransferMemory *t = kern_handle_get((uint32_t)handle, KERN_TMEM);
    if (!t) return IPC_R_BAD_HANDLE;
    if (!size) size = t->size;
    if (!addr || (addr & 0xfff) || (size & 0xfff) || size > t->size || !t->size)
        return R_INVALID_ADDRESS;
    if (!plat_mem_readable(t->addr, size)) return R_INVALID_ADDRESS;
    // 客户端通常先用 AllocateAddressRegion 预留地址、再映射共享内存；预留页在 Windows 上是
    // PAGE_NOACCESS，需要先 commit 才能写入。若该地址本来就可读（已在堆里），直接复制。
    if (!plat_mem_readable(addr, size) && !plat_mem_commit(addr, size)) {
        rt_log("[HLE_WARN] ipc: cannot map shared memory at %#llx+%#llx (not reserved/committed)",
               (unsigned long long)addr, (unsigned long long)size);
        return R_INVALID_ADDRESS;
    }
    if (addr != t->addr) memcpy((void *)(uintptr_t)addr, (void *)(uintptr_t)t->addr, size);
    // 《健身环大冒险》适配：记录客户端真正读写的地址。hidbus 的 JoyPolling transfer memory
    // 没有 on_map 回调，后台采样线程每次写入前用原子读取得这里的最新值；否则它会一直写
    // 源缓冲区，而客户端的副本永远停在映射瞬间的旧数据。
    __atomic_store_n(&t->mapped_addr, addr, __ATOMIC_RELAXED);
    // 日志同时打印源地址：hid 的 0x40000 与 pl:u 的 0x1100000 共享内存各有独立句柄/源缓冲区，
    // 这里按 handle 查表复制，客户端把两块内存映射到不同虚拟地址时不会互相覆盖。
    rt_log("[HLE_INFO] ipc: mapped transfer memory handle=%#x src=%#llx dst=%#llx+%#llx",
           (uint32_t)handle, (unsigned long long)t->addr, (unsigned long long)addr, (unsigned long long)size);
    // 副本已经就绪：通知共享内存服务切换视图（hid 会在回调里把 Npad 状态指针设为 addr）。
    if (t->on_map) t->on_map(t->map_ctx, addr);
    return 0;
}

// ---- SVCs
int ipc_svc(Cpu *c, uint32_t imm) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x13: case 0x51: {   // MapSharedMemory / MapTransferMemory(handle, addr, size, perm)
        x[0] = map_transfer_memory(x[0], x[1], x[2]);
        return 1;
    }
    case 0x14: case 0x52: {   // UnmapSharedMemory / UnmapTransferMemory：HLE 缓冲区常驻，无需真正解除
        x[0] = 0;
        return 1;
    }
    case 0x1F: {   // ConnectToNamedPort(x1 name -> w1 handle)
        char name[13] = {0};
        const char *p = (const char *)(uintptr_t)x[1];
        if (!p || !readable(x[1], 1)) rt_fatal("ConnectToNamedPort: name at %#llx", (unsigned long long)x[1]);
        for (int i = 0; i < 12 && p[i]; i++) name[i] = p[i];
        if (strcmp(name, "sm:")) {
            t_req = c;
            rt_log("[HLE_WARN] ConnectToNamedPort(\"%s\"): only sm: is served", name);
            ipc_backtrace();
            rt_fatal("ConnectToNamedPort(\"%s\"): only sm: is served", name);
        }
        x[0] = 0;
        x[1] = ipc_session_new("sm:", sm_handler, NULL, NULL);
        // 启动阶段唯一允许直接连接的命名端口；打印句柄值，便于与后续 svcSendSyncRequest 的句柄对照。
        rt_log("[HLE_IPC] ConnectToNamedPort(\"sm:\") -> handle=%#x", (uint32_t)x[1]);
        return 1;
    }
    case 0x21: case 0x22: {   // SendSyncRequest(w0 handle) / WithUserBuffer(x0 buffer, x1 size, w2 handle)
        uint32_t h = (uint32_t)(imm == 0x21 ? x[0] : x[2]);
        IpcSession *s = kern_handle_get(h, KERN_SESSION);
        if (!s) {
            rt_log("ipc: svc %#x on %#x, not a session handle", imm, h);
            x[0] = IPC_R_BAD_HANDLE;
            return 1;
        }
        uint32_t *m = (uint32_t *)(uintptr_t)(imm == 0x21 ? c->tpidrro : x[0]);
        if (!m || (imm == 0x22 && x[1] < IPC_MSG_BYTES))
            rt_fatal("ipc: svc %#x message buffer %p size %#llx", imm, (void *)m, (unsigned long long)x[1]);
        const Cpu *outer = t_req;
        t_req = c;
        dispatch(s, m);
        t_req = outer;
        x[0] = 0;
        return 1;
    }
    case 0x15: {   // CreateTransferMemory(x1 address, x2 size, w3 permission -> w1 handle)
        if ((x[1] & 0xfff) || x[1] + x[2] < x[1] || x[1] + x[2] > RT_ADDRESS_LIMIT) {
            x[0] = R_INVALID_ADDRESS;
            return 1;
        }
        if (!x[2] || (x[2] & 0xfff)) {
            x[0] = R_INVALID_SIZE;
            return 1;
        }
        IpcTransferMemory *t = malloc(sizeof *t);
        if (!t) rt_fatal("ipc: transfer memory allocation");
        // 指定字段初始化：IpcTransferMemory 还有 mapped_addr / on_map / map_ctx 三个字段，
        // 未列出的自动为 0/NULL（mapped_addr 在客户端映射时再由 map_transfer_memory 填入）。
        *t = (IpcTransferMemory){.addr = x[1], .size = x[2], .perm = (uint32_t)x[3]};
        x[0] = 0;
        x[1] = kern_handle_new(KERN_TMEM, t);
        return 1;
    }
    }
    return 0;
}

// ---- --probe-ipc
// Hand-built CMIF/TIPC requests in the guest main thread's TLR go through rt_svc, the entry the lifted SVC wrappers
// use: sm: -> audren:u -> GetWorkBufferSize -> an audio renderer with the null mixer, whose frame event the probe
// times while it sends RequestUpdate every frame. A child process checks the unknown-service fatal.
#define PROBE_FRAMES 200
#define PROBE_CHILD_ENV "XC3_PROBE_IPC_CHILD"
#define PROBE_UNKNOWN_SERVICE "lm"
#define H_CURRENT_PROCESS 0xFFFF8001u

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); putchar('\n'); } } while (0)

typedef struct {
    unsigned type, cmd, pid, ncopy, na, nb;
    uint32_t copy[4];
    IpcBuffer a[2], b[2];
    const void *data;
    uint32_t size;
} Msg;

typedef struct {
    uint32_t result, copy[8], move[8];
    unsigned ncopy, nmove;
    const uint8_t *data;
} Reply;

static uint32_t sv(Cpu *c, uint32_t imm, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    c->x[0] = a0;
    c->x[1] = a1;
    c->x[2] = a2;
    c->x[3] = a3;
    rt_svc(c, imm, 0);
    return (uint32_t)c->x[0];
}

static uint32_t *put_buffer(uint32_t *p, IpcBuffer b) {
    p[0] = (uint32_t)b.size;
    p[1] = (uint32_t)b.addr;
    p[2] = (uint32_t)(((b.addr >> 36) & 0x3fffff) << 2) | (uint32_t)(((b.size >> 32) & 0xf) << 24) |
           (uint32_t)(((b.addr >> 32) & 0xf) << 28);
    return p + 3;
}

static void msg_build(uint32_t *m, const Msg *q) {
    memset(m, 0, IPC_MSG_BYTES);
    int tipc = q->type >= T_TIPC_BASE, special = q->pid || q->ncopy;
    m[0] = q->type | q->na << 20 | q->nb << 24;
    uint32_t *p = m + 2;
    if (special) {
        *p++ = (q->pid ? 1u : 0u) | q->ncopy << 1;
        if (q->pid) p += 2;   // the kernel fills the process id in
        for (unsigned i = 0; i < q->ncopy; i++) *p++ = q->copy[i];
    }
    for (unsigned i = 0; i < q->na; i++) p = put_buffer(p, q->a[i]);
    for (unsigned i = 0; i < q->nb; i++) p = put_buffer(p, q->b[i]);
    uint8_t *words = (uint8_t *)p;
    unsigned ndata;
    if (tipc) {
        memcpy(words, q->data, q->size);
        ndata = (q->size + 3) / 4;
    } else {
        uint8_t *payload = (uint8_t *)m + (((words - (uint8_t *)m) + 15) & ~15);
        uint32_t h[4] = {CMIF_IN_MAGIC, 0, q->cmd, 0};
        memcpy(payload, h, 16);
        if (q->size) memcpy(payload + 16, q->data, q->size);
        ndata = (16 + 16 + q->size + 3) / 4;   // libnx reserves the 16-byte alignment pad in the data size
    }
    m[1] = ndata | (special ? 1u << 31 : 0);
}

static void msg_parse(const uint32_t *m, int tipc, Reply *r) {
    memset(r, 0, sizeof *r);
    unsigned nx = (m[0] >> 16) & 0xf;
    const uint32_t *p = m + 2;
    if (m[1] >> 31) {
        uint32_t h = *p++;
        if (h & 1) p += 2;
        r->ncopy = (h >> 1) & 0xf;
        r->nmove = (h >> 5) & 0xf;
        for (unsigned i = 0; i < r->ncopy; i++) r->copy[i] = *p++;
        for (unsigned i = 0; i < r->nmove; i++) r->move[i] = *p++;
    }
    p += 2 * nx;
    if (tipc) {
        r->result = p[0];
        r->data = (const uint8_t *)(p + 1);
        return;
    }
    const uint8_t *payload = (const uint8_t *)m + ((((const uint8_t *)p - (const uint8_t *)m) + 15) & ~15);
    uint32_t h[4];
    memcpy(h, payload, 16);
    r->result = h[0] == CMIF_OUT_MAGIC ? h[2] : 0xFFFFFFFFu;
    r->data = payload + 16;
}

// One request on the TLR message buffer; the kernel result of SendSyncRequest, the service result in r->result.
static uint32_t call(Cpu *c, uint32_t h, const Msg *q, Reply *r) {
    uint32_t *m = (uint32_t *)(uintptr_t)c->tpidrro;
    msg_build(m, q);
    uint32_t k = sv(c, 0x21, h, 0, 0, 0);
    if (k) return k;
    msg_parse(m, q->type >= T_TIPC_BASE, r);
    return 0;
}

static uint32_t cmd(Cpu *c, uint32_t h, unsigned id, const void *data, uint32_t size, Reply *r) {
    Msg q = {.type = T_REQUEST, .cmd = id, .data = data, .size = size};
    uint32_t k = call(c, h, &q, r);
    return k ? k : r->result;
}

static uint32_t close_handle(Cpu *c, uint32_t h) { return sv(c, 0x16, h, 0, 0, 0); }

static uint32_t connect_sm(Cpu *c) {
    static const char port[] = "sm:";
    uint32_t r = sv(c, 0x1F, 0, (uint64_t)(uintptr_t)port, 0, 0);
    CHECK(r == 0 && c->x[1], "ConnectToNamedPort(sm:) %#x", r);
    return (uint32_t)c->x[1];
}

static uint32_t get_service(Cpu *c, uint32_t sm, const char *name, int tipc) {
    char n[8] = {0};
    memcpy(n, name, strlen(name));
    Msg q = {.type = tipc ? T_TIPC_BASE + 1 : T_REQUEST, .cmd = 1, .data = n, .size = 8};
    Reply r;
    uint32_t k = call(c, sm, &q, &r);
    CHECK(!k && !r.result && r.nmove == 1, "%s GetServiceHandle(%s): kernel %#x result %#x move %u",
          tipc ? "TIPC" : "CMIF", name, k, r.result, r.nmove);
    return r.nmove ? r.move[0] : 0;
}

// A XC3-like renderer: 48 kHz, 240-sample (5 ms) frames, final mix plus submixes, two sinks, REV11.
static const AudrenParameter g_param = {
    .sample_rate = 48000, .sample_count = 240, .mix_buffer_count = 24, .submix_count = 8, .voice_count = 192,
    .sink_count = 2, .effect_count = 12, .revision = AUDREN_REV(11)};

typedef struct {
    uint8_t *in, *out, *perf;
    uint32_t in_size, out_total, voices_out;
    int16_t *pcm;
} Update;

static void update_build(Update *u, int first) {
    const AudrenParameter *p = &g_param;
    uint32_t npools = (uint32_t)p->effect_count + 4u * (uint32_t)p->voice_count, mc = (uint32_t)p->submix_count + 1;
    AudrenHeader h = {.revision = p->revision, .behavior = 0x10, .memory_pools = npools * sizeof(AudrenPoolIn),
                      .voices = (uint32_t)p->voice_count * sizeof(AudrenVoiceIn),
                      .effects = (uint32_t)p->effect_count * sizeof(AudrenEffectIn), .mixes = mc * sizeof(AudrenMixIn),
                      .sinks = (uint32_t)p->sink_count * sizeof(AudrenSinkIn), .performance = 0x10};
    h.total = sizeof h + h.behavior + h.memory_pools + h.voice_resources + h.voices + h.effects + h.splitters +
              h.mixes + h.sinks + h.performance + h.render_info;
    u->in_size = h.total;
    memset(u->in, 0, h.total);
    uint8_t *w = u->in;
    memcpy(w, &h, sizeof h);
    w += sizeof h + h.behavior + h.memory_pools + h.voice_resources;
    for (int i = 0; i < p->voice_count; i++) {
        AudrenVoiceIn v = {.id = (uint32_t)i};
        if (i == 0) {   // one PCM16 voice with a 100 ms buffer: consumed after 20 frames
            v = (AudrenVoiceIn){.id = 0, .is_new = (uint8_t)first, .in_use = 1, .play_state = PLAY_STARTED,
                                .sample_format = FMT_PCM16, .sample_rate = 48000, .channel_count = 1, .pitch = 1,
                                .volume = 1, .mix_id = 0, .splitter_id = 0xffffffffu, .wave_buffer_count = 1};
            v.wave_buffers[0] = (AudrenWaveBuffer){.address = (uint64_t)(uintptr_t)u->pcm, .size = 4800 * 2,
                                                   .end = 4800, .sent = (uint8_t)!first};
            for (int k = 1; k < 4; k++) v.wave_buffers[k].sent = 1;
        }
        memcpy(w, &v, sizeof v);
        w += sizeof v;
    }
    w += h.effects + h.splitters;
    AudrenMixIn mix = {.volume = 1, .sample_rate = 48000, .buffer_count = 6, .in_use = 1, .dest_mix_id = 0x7fffffff,
                       .dest_splitter_id = 0xffffffffu};
    memcpy(w, &mix, sizeof mix);
    w += h.mixes;
    AudrenSinkIn sink = {.type = SINK_DEVICE, .in_use = 1, .input_count = 2, .inputs = {0, 1}};
    memcpy(w, &sink, sizeof sink);
    u->out_total = (uint32_t)sizeof h + npools * sizeof(AudrenPoolOut) + (uint32_t)p->voice_count * sizeof(AudrenVoiceOut) +
                   (uint32_t)p->effect_count * 0x90u + (uint32_t)p->sink_count * sizeof(AudrenSinkOut) + 0x10 +
                   AUDREN_BEHAVIOR_OUT + AUDREN_RENDER_INFO_OUT;
    u->voices_out = (uint32_t)sizeof h + npools * sizeof(AudrenPoolOut);
}

static uint32_t request_update(Cpu *c, uint32_t ren, Update *u, uint64_t *frames, AudrenVoiceOut *voice0) {
    Msg q = {.type = T_REQUEST, .cmd = 4, .na = 1, .nb = 2};
    q.a[0] = (IpcBuffer){(uint64_t)(uintptr_t)u->in, u->in_size, 0};
    q.b[0] = (IpcBuffer){(uint64_t)(uintptr_t)u->out, 0x8000, 0};
    q.b[1] = (IpcBuffer){(uint64_t)(uintptr_t)u->perf, 0x100, 1};
    Reply r;
    uint32_t k = call(c, ren, &q, &r);
    if (k || r.result) return k ? k : r.result;
    AudrenHeader o;
    memcpy(&o, u->out, sizeof o);
    if (o.revision != g_param.revision || o.total != u->out_total) return 0xFFFFFFFFu;
    memcpy(frames, u->out + o.total - AUDREN_RENDER_INFO_OUT, 8);
    memcpy(voice0, u->out + u->voices_out, sizeof *voice0);
    return 0;
}

static void probe_renderer(Cpu *c, uint32_t audren) {
    Reply r;
    // GetWorkBufferSize(AudioRendererParameterInternal) -> u64
    uint32_t res = cmd(c, audren, 1, &g_param, sizeof g_param, &r);
    uint64_t work = 0;
    if (!res) memcpy(&work, r.data, 8);
    printf("audren:u GetWorkBufferSize(48000 Hz x240, %d voices, %d submixes, %d effects, REV11) -> result %#x, "
           "%#llx bytes\n", g_param.voice_count, g_param.submix_count, g_param.effect_count, res,
           (unsigned long long)work);
    CHECK(!res && work >= 0x1000 && work < (256u << 20) && !(work & 0xfff), "GetWorkBufferSize");
    if (res || !work) return;

    // OpenAudioRenderer(param, pad, work size, aruid; pid; copy transfer memory, current process)
    uint8_t *wb = mem_kernel_alloc(work, 0x1000);
    uint32_t tm = 0;
    res = sv(c, 0x15, 0, (uint64_t)(uintptr_t)wb, work, 0);
    tm = (uint32_t)c->x[1];
    CHECK(!res, "CreateTransferMemory %#x", res);
    struct { AudrenParameter p; uint32_t pad; uint64_t work, aruid; } open = {g_param, 0, work, 0};
    Msg q = {.type = T_REQUEST, .cmd = 0, .pid = 1, .ncopy = 2, .copy = {tm, H_CURRENT_PROCESS}, .data = &open,
             .size = sizeof open};
    long live0 = ipc_sessions_live();
    uint64_t released0 = ipc_sessions_released();
    uint32_t k = call(c, audren, &q, &r);
    CHECK(!k && !r.result && r.nmove == 1 && audren_renderers_live() == 1, "OpenAudioRenderer: kernel %#x result %#x",
          k, r.result);
    if (k || r.result || !r.nmove) return;
    uint32_t ren = r.move[0];
    int32_t rate = 0, count = 0;
    if (!cmd(c, ren, 0, NULL, 0, &r)) memcpy(&rate, r.data, 4);
    if (!cmd(c, ren, 1, NULL, 0, &r)) memcpy(&count, r.data, 4);
    CHECK(rate == 48000 && count == 240, "GetSampleRate %d, GetSampleCount %d", rate, count);
    res = cmd(c, ren, 7, NULL, 0, &r);   // QuerySystemEvent
    uint32_t ev = !res && r.ncopy == 1 ? r.copy[0] : 0;
    CHECK(ev, "QuerySystemEvent: result %#x, %u copy handles", res, r.ncopy);

    Update u = {mem_kernel_alloc(0x40000, 64), mem_kernel_alloc(0x8000, 64), mem_kernel_alloc(0x100, 64), 0, 0, 0,
                mem_kernel_alloc(4800 * 2, 64)};
    for (int i = 0; i < 4800; i++) u.pcm[i] = (int16_t)(i * 7);
    uint64_t frames = ~0ull;
    AudrenVoiceOut v0 = {0};
    update_build(&u, 1);
    res = request_update(c, ren, &u, &frames, &v0);
    CHECK(!res && frames == 0, "RequestUpdate before Start: %#x, %llu frames", res, (unsigned long long)frames);
    update_build(&u, 0);
    CHECK(!cmd(c, ren, 5, NULL, 0, &r), "Start");
    uint32_t state = 1;
    if (!cmd(c, ren, 3, NULL, 0, &r)) memcpy(&state, r.data, 4);
    CHECK(state == 0, "GetState after Start: %u", state);

    // Every frame, as the game's audio thread does: wait for the event, clear it, RequestUpdate.
    uint32_t hs[1] = {ev};
    sv(c, 0x17, ev, 0, 0, 0);
    uint64_t t0 = 0, t1 = 0, f0 = 0, f1 = 0, worst = 0, prev = 0;
    int waits_ok = 0, updates_ok = 0;
    for (int i = 0; i < PROBE_FRAMES; i++) {
        uint32_t w = sv(c, 0x18, 0, (uint64_t)(uintptr_t)hs, 1, 1000000000ull);
        uint64_t now = kern_now_ns();
        waits_ok += w == 0;
        sv(c, 0x17, ev, 0, 0, 0);
        uint64_t f = 0;
        updates_ok += request_update(c, ren, &u, &f, &v0) == 0;
        if (i == 0) t0 = now, f0 = f;
        if (i && now - prev > worst) worst = now - prev;
        prev = t1 = now;
        f1 = f;
    }
    double period = (double)(t1 - t0) / (PROBE_FRAMES - 1) / 1e6, expect = 1e3 * g_param.sample_count / g_param.sample_rate;
    double rendered = (double)(f1 - f0), elapsed = (double)(t1 - t0) / 1e6 / expect;
    printf("render tick: %d waits on the frame event (%d ok), %d RequestUpdate (%d ok); mean period %.3f ms (expect "
           "%.3f), worst gap %.3f ms; frames rendered %llu over %.1f periods\n", PROBE_FRAMES, waits_ok, PROBE_FRAMES,
           updates_ok, period, expect, (double)worst / 1e6, (unsigned long long)(f1 - f0), elapsed);
    CHECK(waits_ok == PROBE_FRAMES && updates_ok == PROBE_FRAMES, "event waits / updates");
    CHECK(period > expect * 0.9 && period < expect * 1.1, "frame event period %.3f ms", period);
    CHECK(rendered > elapsed - 3 && rendered < elapsed + 3, "frames rendered %.0f vs elapsed %.1f", rendered, elapsed);
    printf("voice 0 (PCM16, 4800 samples): played %llu, wave buffers consumed %u\n",
           (unsigned long long)v0.played_samples, v0.wave_buffers_consumed);
    CHECK(v0.played_samples == 4800 && v0.wave_buffers_consumed == 1, "voice clock with the null mixer");

    CHECK(!cmd(c, ren, 6, NULL, 0, &r), "Stop");
    if (!cmd(c, ren, 3, NULL, 0, &r)) memcpy(&state, r.data, 4);
    CHECK(state == 1, "GetState after Stop: %u", state);
    res = close_handle(c, ren);
    long live1 = ipc_sessions_live();
    uint64_t released1 = ipc_sessions_released();
    printf("CloseHandle(IAudioRenderer) -> %#x: sessions %ld -> %ld, released +%llu, renderers running %ld\n", res,
           live0 + 1, live1, (unsigned long long)(released1 - released0), audren_renderers_live());
    CHECK(!res && live1 == live0 && released1 == released0 + 1 && audren_renderers_live() == 0, "renderer close");
    CHECK(!close_handle(c, ev) && !close_handle(c, tm), "close event and transfer memory");
    mem_kernel_free(u.in, 0x40000);
    mem_kernel_free(u.out, 0x8000);
    mem_kernel_free(u.perf, 0x100);
    mem_kernel_free(u.pcm, 4800 * 2);
    mem_kernel_free(wb, work);
}

static void probe_main(Cpu *c) {
    Reply r;
    uint32_t sm = connect_sm(c);
    Msg reg = {.type = T_REQUEST, .cmd = 0, .pid = 1, .data = (const uint64_t[]){0}, .size = 8};
    uint32_t k = call(c, sm, &reg, &r);
    CHECK(!k && !r.result, "sm: RegisterClient: kernel %#x result %#x", k, r.result);
    uint32_t audren = get_service(c, sm, "audren:u", 0);
    uint32_t dup = get_service(c, sm, "audren:u", 1);
    printf("sm: connected, RegisterClient ok, GetServiceHandle(audren:u) -> %#x (CMIF), %#x (TIPC)\n", audren, dup);
    uint64_t released0 = ipc_sessions_released();
    CHECK(!close_handle(c, dup) && ipc_sessions_released() == released0 + 1, "CloseHandle(TIPC audren:u)");
    Msg qpb = {.type = T_CONTROL, .cmd = 3};
    k = call(c, audren, &qpb, &r);
    uint16_t pbs = 0;
    if (!k && !r.result) memcpy(&pbs, r.data, 2);
    CHECK(pbs == POINTER_BUFFER_SIZE, "QueryPointerBufferSize %#x", pbs);
    CHECK(sv(c, 0x21, 0x0fff, 0, 0, 0) == IPC_R_BAD_HANDLE, "SendSyncRequest on a bad handle");
    if (audren) probe_renderer(c, audren);
    CHECK(!close_handle(c, audren) && !close_handle(c, sm), "close audren:u and sm:");
    printf("sessions alive at the end: %ld, released %llu\n", ipc_sessions_live(),
           (unsigned long long)ipc_sessions_released());
    CHECK(ipc_sessions_live() == 0, "sessions leaked");
}

static void child_main(Cpu *c) {
    uint32_t sm = connect_sm(c);
    get_service(c, sm, PROBE_UNKNOWN_SERVICE, 0);
    printf("child: GetServiceHandle(%s) returned\n", PROBE_UNKNOWN_SERVICE);
}

// Re-run this executable with the same arguments and PROBE_CHILD_ENV set; it must stop with the named fatal.
static void probe_unknown_service(void) {
    static char out[65536];
    int code = plat_run_self(PROBE_CHILD_ENV, "1", out, sizeof out, 30000);
    if (code < 0) rt_fatal("probe-ipc: cannot start the child");
    const char *want = "FATAL: sm: service \"" PROBE_UNKNOWN_SERVICE "\" is not implemented";
    const char *line = strstr(out, want);
    printf("child GetServiceHandle(%s): exit code %d, %s\n", PROBE_UNKNOWN_SERVICE, code,
           line ? "named fatal seen" : "named fatal MISSING");
    if (line) printf("  child: %.*s\n", (int)strcspn(line, "\r\n"), line);
    CHECK(code == 70 && line, "unknown service fatal (child output: %s)", out);
}

// ---- the game's own nn::audio client: main's PLT stubs -> lifted sdk -> SVCs -> this file
#define SYM_INIT_PARAM "_ZN2nn5audio32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE"
#define SYM_WORK_SIZE "_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE"
#define SYM_OPEN "_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm"
#define SYM_CONFIG_SIZE "_ZN2nn5audio36GetAudioRendererConfigWorkBufferSizeERKNS0_22AudioRendererParameterE"
#define SYM_CONFIG_INIT "_ZN2nn5audio29InitializeAudioRendererConfigEPNS0_19AudioRendererConfigERKNS0_22AudioRendererParameterEPvm"
#define SYM_START "_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE"
#define SYM_STOP "_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE"
#define SYM_UPDATE "_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE"
#define SYM_FRAMES "_ZN2nn5audio33GetAudioRendererElapsedFrameCountEPKNS0_19AudioRendererConfigE"
#define SYM_CLOSE "_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE"
#define SYM_WAIT_EVENT "_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE"

static int revision_number_of(uint32_t rev) { return (int)(rev >> 24) - '0'; }

static uint64_t stub(const char *sym) {
    uint64_t a = ldr_plt_stub("main", sym);
    if (!a) rt_fatal("probe-ipc: no PLT stub for %s in main", sym);
    return a;
}

// Without nn::init::Start the SDK's own initialisation has not run; the probe sets up the two things the audio client
// path reads (found by running it):
// - the "current thread object" at TLR+0x1F8 is the kernel's zeroed placeholder. SdkMutex compares its lock tag with
//   ThreadType+0x1B0 (sdk+0x13186c), which nnosInitialize sets to the thread's handle; a zero there makes every free
//   mutex look owned by the caller (__cxa_guard_acquire in nn::sm::Initialize aborts);
// - sdk's full DT_INIT needs nn::os initialised (its TLS slot constructor reaches ThreadManager), which is the boot
//   sequence's job. The audio client only needs its two sf heap constructors: 16 KiB ExpHeaps on static buffers,
//   stored at sdk+0xd37e90 and sdk+0xd3bec0 (CreateAudioRendererManagerByHipc reads the second). The 1.4.3 SDK creates
//   that heap lazily; its OpenAudioRenderer takes nn::audio::detail::g_RendererResourceSemaphore first, which the
//   constructor at sdk+0x221fb0 initializes (two renderers).
static void sdk_prepare(Cpu *c) {
    Cpu *again;
    ST32(LD64(c->tpidrro + 0x1F8) + 0x1B0, kern_main_thread(&again));
    const RtLoaded *sdk = ldr_module(2);
    static const uint64_t ctors_121[] = {0x1dcbd0, 0x1de8a0}, ctors_143[] = {0x221fb0};
    const uint64_t *heap_ctors = RT_V143 ? ctors_143 : ctors_121;
    unsigned nctors = RT_V143 ? sizeof ctors_143 / sizeof *ctors_143 : sizeof ctors_121 / sizeof *ctors_121;
    for (unsigned k = 0; k < nctors; k++) {
        int found = 0;
        for (uint64_t e = 0; e < sdk->init_array_size; e += 8)
            found |= LD64(sdk->init_array + e) == sdk->base + heap_ctors[k];
        if (!found) rt_fatal("probe-ipc: sdk+%#llx is not an sdk constructor", (unsigned long long)heap_ctors[k]);
        rt_call(c, sdk->base + heap_ctors[k], 0);
    }
}

static void probe_sdk_client(Cpu *c) {
    unsigned trace = rt_trace;
    rt_trace |= RT_TRACE_IPC;   // log the requests the SDK sends during set-up
    sdk_prepare(c);
    uint64_t requests0 = (uint64_t)plat_cas64(&g_requests, 0, 0);
    uint64_t released0 = ipc_sessions_released();
    int32_t *param = mem_kernel_alloc(0x100, 64);
    rt_call(c, stub(SYM_INIT_PARAM), 1, (uint64_t)(uintptr_t)param);
    printf("sdk: InitializeAudioRendererParameter -> %d Hz x%d, mix buffers %d, revision word %#x (REV%d)\n", param[0],
           param[1], param[2], (uint32_t)param[13], revision_number_of((uint32_t)param[13]));
    CHECK(param[0] == 48000 && param[1] == 240 && (uint32_t)param[13] == AUDREN_REV(RT_V143 ? 15 : 11),
          "SDK default parameter (XC3 1.2.1 builds REV11 requests, 1.4.3 REV15)");
    param[2] = g_param.mix_buffer_count, param[3] = g_param.submix_count, param[4] = g_param.voice_count;
    param[5] = g_param.sink_count, param[6] = g_param.effect_count;
    uint64_t work = rt_call(c, stub(SYM_WORK_SIZE), 1, (uint64_t)(uintptr_t)param);
    printf("sdk: GetAudioRendererWorkBufferSize -> %#llx (service %#x + client part)\n", (unsigned long long)work,
           AUDREN_WORK_BUFFER_BYTES);
    CHECK(work >= AUDREN_WORK_BUFFER_BYTES && work < (64u << 20), "SDK GetAudioRendererWorkBufferSize %#llx",
          (unsigned long long)work);
    uint8_t *wb = mem_kernel_alloc(work, 0x1000), *event = mem_kernel_alloc(0x100, 64);
    uint64_t *handle = mem_kernel_alloc(0x40, 64);   // AudioRendererHandle: 16 bytes, passed in x0 and x1
    uint32_t r = (uint32_t)rt_call(c, stub(SYM_OPEN), 5, (uint64_t)(uintptr_t)handle, (uint64_t)(uintptr_t)event,
                                   (uint64_t)(uintptr_t)param, (uint64_t)(uintptr_t)wb, work);
    printf("sdk: OpenAudioRenderer -> %#x, renderers running %ld\n", r, audren_renderers_live());
    CHECK(!r && handle[0] && audren_renderers_live() == 1, "SDK OpenAudioRenderer %#x", r);
    if (r) return;
    uint64_t csize = rt_call(c, stub(SYM_CONFIG_SIZE), 1, (uint64_t)(uintptr_t)param);
    uint8_t *cbuf = mem_kernel_alloc(csize, 0x1000), *config = mem_kernel_alloc(0x200, 64);
    rt_call(c, stub(SYM_CONFIG_INIT), 4, (uint64_t)(uintptr_t)config, (uint64_t)(uintptr_t)param,
            (uint64_t)(uintptr_t)cbuf, csize);
    rt_call(c, stub(SYM_START), 2, handle[0], handle[1]);
    uint64_t t0 = 0, t1 = 0;
    int bad = 0, f0 = 0, f1 = 0;
    for (int i = 0; i < PROBE_FRAMES; i++) {
        rt_call(c, stub(SYM_WAIT_EVENT), 1, (uint64_t)(uintptr_t)event);
        uint64_t now = kern_now_ns();
        bad += rt_call(c, stub(SYM_UPDATE), 3, handle[0], handle[1], (uint64_t)(uintptr_t)config) != 0;
        int f = (int)rt_call(c, stub(SYM_FRAMES), 1, (uint64_t)(uintptr_t)config);
        if (!i) t0 = now, f0 = f;
        t1 = now, f1 = f;
        rt_trace = trace;   // the first update is logged, the rest is quiet
    }
    double period = (double)(t1 - t0) / (PROBE_FRAMES - 1) / 1e6;
    printf("sdk: %d x WaitSystemEvent + RequestUpdateAudioRenderer: %d failed, mean period %.3f ms, elapsed frames "
           "%d -> %d\n", PROBE_FRAMES, bad, period, f0, f1);
    CHECK(!bad && period > 4.5 && period < 5.5 && f1 - f0 >= PROBE_FRAMES - 4 && f1 - f0 <= PROBE_FRAMES + 2,
          "SDK render loop");
    rt_call(c, stub(SYM_STOP), 2, handle[0], handle[1]);
    rt_call(c, stub(SYM_CLOSE), 2, handle[0], handle[1]);
    uint64_t requests = (uint64_t)plat_cas64(&g_requests, 0, 0) - requests0;
    printf("sdk: CloseAudioRenderer: renderers running %ld, sessions released +%llu; %llu requests served for the "
           "lifted client (sm: kept open by the SDK: %ld session)\n", audren_renderers_live(),
           (unsigned long long)(ipc_sessions_released() - released0), (unsigned long long)requests,
           ipc_sessions_live());
    // The 1.2.1 SDK closes the renderer, device and manager sessions and keeps sm; the 1.4.3 SDK keeps the
    // audren:u manager it created lazily, beside sm.
    CHECK(audren_renderers_live() == 0 && ipc_sessions_released() - released0 >= (RT_V143 ? 1u : 3u) &&
              ipc_sessions_live() == (RT_V143 ? 2 : 1),
          "SDK CloseAudioRenderer");
    rt_trace = trace;
}

static void guest_main(Cpu *c) {
    probe_main(c);
    probe_sdk_client(c);
}

int probe_ipc(void) {
    if (getenv(PROBE_CHILD_ENV)) {
        kern_run_on_guest_main(child_main);
        return 0;
    }
    ldr_load(rt_config()->exefs);
    kern_run_on_guest_main(guest_main);
    probe_unknown_service();
    RtStats s = rt_stats();
    printf("stats: %llu SVCs, %llu threads, %llu host calls\n", (unsigned long long)s.svcs,
           (unsigned long long)s.threads, (unsigned long long)s.host_calls);
    if (failures) {
        printf("probe-ipc: FAILED (%d failures)\n", failures);
        return 1;
    }
    printf("probe-ipc: passed\n");
    return 0;
}
