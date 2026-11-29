// 《健身环大冒险》适配：拦截 nn::diag::detail::AbortImpl / VAbortImpl。
//
// 游戏触发 NN_ABORT 时，SDK 自带的 VAbortImpl 会先尝试遍历 UserExceptionInfo 并打印
// “User Backtrace”。本项目的 guest 栈帧/异常信息并不完整，遍历到 0x7002b0d004 这类
// 越界地址时会在打印阶段二次崩溃，真正的断言表达式反而看不到。
//
// 这里用 HOST_OVERRIDE 直接替换 SDK 的导入符号，在 abort 发生的第一时间只读地取出：
//   expr / func / file / line / Result
// 打印一行 [HLE_FATAL] NN_ABORT ...，然后 rt_fatal 退出；完全不调用 GetExceptionInfo，
// 也不解析 UserExceptionInfo，因此不会再触发二次越界。
//
// 注意：所有 guest 指针都要先经过 plat_mem_readable 检查，字符串按字节读取并限制长度，
// 即使断言参数本身已经损坏也只打印 <bad pointer>，不会让诊断代码再次崩溃。
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"

// 读取 guest 的 NUL 结尾字符串；不可读/为空时返回固定占位文本。buf 始终以 NUL 结尾。
static const char *guest_string(uint64_t addr, char *buf, size_t cap) {
    if (!addr || !cap) return "<null>";
    if (!plat_mem_readable(addr, 1)) return "<bad pointer>";
    size_t n = 0;
    for (; n + 1 < cap; n++) {
        if (!plat_mem_readable(addr + n, 1)) break;
        char c = *(const char *)(uintptr_t)(addr + n);
        if (!c) break;
        buf[n] = c;
    }
    buf[n] = 0;
    return buf;
}

// AbortImpl 的 Result 参数通常是指针（x4）；如果指针不可读，就把 x4 原样当作值打印。
static void result_text(uint64_t ptr, char *buf, size_t cap, int *is_pointer) {
    uint32_t value = 0;
    if (ptr && plat_mem_readable(ptr, sizeof value)) {
        memcpy(&value, (const void *)(uintptr_t)ptr, sizeof value);
        snprintf(buf, cap, "%#x", value);
        *is_pointer = 1;
    } else {
        snprintf(buf, cap, "%#x (raw arg)", (uint32_t)ptr);
        *is_pointer = 0;
    }
}

// AbortImpl(expr, func, file, line, const Result*, const UserExceptionInfo*)：
// 只打印前五个参数；UserExceptionInfo（x5）完全不读。
static void ov_abort_impl(Cpu *c) {
    char expr[512], func[256], file[512], result[64], caller[160];
    int result_is_ptr = 0;
    const char *e = guest_string(c->x[0], expr, sizeof expr);
    const char *f = guest_string(c->x[1], func, sizeof func);
    const char *fl = guest_string(c->x[2], file, sizeof file);
    int line = (int32_t)c->x[3];
    result_text(c->x[4], result, sizeof result, &result_is_ptr);
    ldr_describe(c->x[30] - 4, caller, sizeof caller);

    rt_log("[HLE_FATAL] NN_ABORT at %s:%d (%s): %s, result=%s (arg x4=%#llx%s)", fl, line, f, e, result,
           (unsigned long long)c->x[4], result_is_ptr ? "" : ", not readable");
    rt_log("[HLE_FATAL] NN_ABORT caller %s", caller);
    rt_fatal("NN_ABORT at %s:%d (%s): %s (result %s)", fl, line, f, e, result);
}

// VAbortImpl(expr, func, file, line, const Result*, const UserExceptionInfo*, const char* fmt, va_list)：
// 同样只打印前五个参数。fmt/va_list 不展开，避免在崩溃路径里再做一次格式化。
static void ov_vabort_impl(Cpu *c) {
    ov_abort_impl(c);
}

// 部分 SDK 版本还会导出这几个 AbortImpl 重载；多注册不会造成副作用（没有导入时条目不会被使用）。
HOST_OVERRIDE("_ZN2nn4diag6detail10VAbortImplEPKcS3_S3_iPKNS_6ResultEPKNS_2os17UserExceptionInfoES3_St9__va_list",
               ov_vabort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultEPKNS_2os17UserExceptionInfoE",
               ov_abort_impl);
// 生成代码里 f_7002f57290 的 abort 调用传了 6 个参数（expr/func/file/line/result/fmt），
// 对应下面这个重载；它是实际最先命中的符号，VAbortImpl 只是内部再调用。
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultES3_", ov_abort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iPKNS_6ResultE", ov_abort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iNS_6ResultE", ov_abort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_i", ov_abort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail9AbortImplEPKcS3_S3_iRKNS_6ResultE", ov_abort_impl);
HOST_OVERRIDE("_ZN2nn4diag6detail10VAbortImplEPKcS3_S3_iPKNS_6ResultES3_St9__va_list",
               ov_vabort_impl);
