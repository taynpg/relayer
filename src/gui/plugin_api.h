#ifndef RELAYER_PLUGIN_API_H
#define RELAYER_PLUGIN_API_H

/* ============================================================================
 * relayer 插件 C ABI v1 — 接口规范
 * ----------------------------------------------------------------------------
 * 本头文件是宿主与插件之间唯一契约，同时面向人类与 AI 代码生成。按下列规则
 * 实现即可写出可被 relayer 加载的插件；完整参考实现附在文件末尾的注释中。
 *
 * [1] 定位与边界
 *   - 纯 C ABI：插件可用任意语言/编译器生成动态库（C、C++、Rust、Go 等），
 *     不要求与宿主使用同一工具链；只需导出未修饰的 C 符号、结构体内存布局与本
 *     文件一致、调用约定一致（Windows x86_64 下各主流编译器默认一致；32 位
 *     x86 需显式统一为 __cdecl）。
 *   - 不跨越 DLL 边界传递 Qt / STL 对象、异常、回调函数指针以外的函数指针、
 *     或由对方释放的堆内存。插件内部可自由使用任何语言特性。
 *   - 字符串一律 UTF-8。元数据字段以 '\0' 结尾；emit_output 的 text 由 length
 *     明确给出字节数（允许含换行，不要求以 '\0' 结尾）。
 *
 * [2] 加载与生命周期（宿主侧调用顺序）
 *   1) 扫描可执行文件同级 plugins/ 目录中的 *.dll（Windows）/ *.so（其他平台）。
 *   2) 加载 DLL → 解析 relayer_plugin_abi → 必须等于 RELAYER_PLUGIN_ABI_VERSION。
 *   3) 解析 relayer_plugin_info → 校验结构体 size / abi_version / 函数表全部字段。
 *      此时不执行任何功能函数；界面据此填充插件下拉框与函数名列表。
 *   4) 用户点「加载」→ 若存在 relayer_plugin_init 则调用，返回 0 才算加载成功。
 *   5) 用户点「执行」→ 在工作线程调用所选 RelayerPluginFunction.invoke(&ctx)。
 *   6) 用户点「卸载」→ 若存在 relayer_plugin_shutdown 则调用，然后卸载 DLL。
 *      ※ 执行期间禁止卸载；用户点「终止」后插件若 3 秒内未响应，宿主会强制
 *        结束工作线程并跳过 shutdown 直接卸载，此后须重新加载才能再用。
 *
 * [3] 内存与所有权
 *   - relayer_plugin_info() 返回的 RelayerPluginInfo 及其指向的所有字符串、
 *     RelayerPluginFunction 数组与函数指针，必须在 relayer_plugin_shutdown()
 *     之前一直有效（建议用 static const 定义）；宿主只读、不释放。
 *   - RelayerPluginContext 由宿主分配并填充，插件只读；不得修改或释放 ctx、
 *     ctx->input 或 user_data。
 *   - 输出通过 ctx->emit_output(ctx->user_data, text, length) 逐段写回，不返回
 *     字符串所有权；回调内部由宿主切到 GUI 线程，插件无需关心线程同步。
 *   - 进度通过 ctx->report_progress(ctx->user_data, percent, text, length) 上报，
 *     percent 为 0..100（或 -1 表示不确定进度），text 为可选进度说明，同样由
 *     宿主切到 GUI 线程；短任务可不调用，宿主在执行结束时显示 100%。
 *
 * [4] 线程与取消
 *   - invoke() 在宿主工作线程执行，不在 GUI 线程；不得访问界面对象。
 *   - 耗时函数应周期性调用 ctx->report_progress 上报进度，并周期性调用
 *     ctx->is_cancelled(ctx->user_data)；返回非 0 时尽快清理并返回
 *     RELAYER_PLUGIN_ERR_CANCELLED。
 *   - 短函数可不检查取消标志，但宿主仍会在 3 秒宽限后强制终止无响应任务。
 *
 * [5] 最小实现清单（AI 生成新插件时按此顺序）
 *   1) #include "plugin_api.h"；C/C++ 编译本插件时定义 RELAYER_PLUGIN_BUILD。
 *   2) 用 static const 定义 RelayerPluginFunction[]（每项填 name、description、
 *      可选 usage、invoke，全部为 UTF-8 字面量）。
 *   3) 用 static const 定义 RelayerPluginInfo，size 填 sizeof(RelayerPluginInfo)，
 *      abi_version 填 RELAYER_PLUGIN_ABI_VERSION。
 *   4) 导出 relayer_plugin_abi 与 relayer_plugin_info（extern "C" / no_mangle）；
 *      relayer_plugin_init / relayer_plugin_shutdown 可省略。
 *   5) 每个 invoke 先检查 ctx->size >= sizeof(RelayerPluginContext) 与
 *      ctx->input 非空；通过 emit_output 输出结果、通过 report_progress 上报
 *      进度（可选）；返回 RELAYER_PLUGIN_* 之一。
 *   6) 捕获插件内部所有异常，绝不让异常穿越 C ABI 边界。
 * ========================================================================== */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RELAYER_PLUGIN_ABI_VERSION 1u

/* 宿主包含本头文件时不定义 RELAYER_PLUGIN_BUILD，宏为空；
 * 插件包含本头文件时定义 RELAYER_PLUGIN_BUILD，导出 C 符号。 */
#if defined(_WIN32) && defined(RELAYER_PLUGIN_BUILD)
#define RELAYER_PLUGIN_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define RELAYER_PLUGIN_API __attribute__((visibility("default")))
#else
#define RELAYER_PLUGIN_API
#endif

/* invoke / init 的返回值；宿主按返回码在输出区显示状态 */
#define RELAYER_PLUGIN_OK              0
#define RELAYER_PLUGIN_ERR_INVALID_ARG (-1)
#define RELAYER_PLUGIN_ERR_CANCELLED   (-2)
#define RELAYER_PLUGIN_ERR_FAILED      (-3)

/* 单次执行上下文 —— 宿主分配并填充，插件只读
 * 字段             方向   说明
 * size             IN     sizeof(RelayerPluginContext)，插件应校验 >= 本版本大小
 * reserved         IN     保留，宿主置 0
 * input            IN     输入框内容，UTF-8，非 NULL，以 '\0' 结尾
 * input_length     IN     input 的字节数，不含结尾 '\0'
 * user_data        IN     透传给下面两个回调的宿主句柄
 * emit_output      IN     追加输出文本：callback(user_data, text, length)
 * is_cancelled     IN     查询用户是否点了「终止」：非 0 表示应尽快退出
 * report_progress  IN     上报进度：callback(user_data, percent, text, length)
 *                         percent 为 0..100，-1 表示不确定进度（忙碌态）；
 *                         text 为可选 UTF-8 进度说明，可为 NULL / length=0
 *                         宿主会忽略超出 [-1, 100] 的值
 */
typedef struct RelayerPluginContext {
    uint32_t size;
    uint32_t reserved;
    const char* input;
    size_t input_length;
    void* user_data;
    void (*emit_output)(void* user_data, const char* text, size_t length);
    int (*is_cancelled)(void* user_data);
    void (*report_progress)(void* user_data, int percent, const char* text, size_t length);
} RelayerPluginContext;

/* 功能函数签名：返回 RELAYER_PLUGIN_*；输出只经 ctx->emit_output 写回 */
typedef int (*RelayerPluginFunctionFn)(const RelayerPluginContext* ctx);

/* 单个功能函数描述符 —— 插件以 static const 提供，宿主只读
 * name        必填，UTF-8，显示在左侧函数名列表
 * description 必填，UTF-8，点击函数名后显示的函数介绍
 * usage       可选，UTF-8，输入格式提示（可为 NULL），同时作为输入框 placeholder
 * invoke      必填，纯计算函数实现（在工作线程调用）
 */
typedef struct RelayerPluginFunction {
    const char* name;
    const char* description;
    const char* usage;
    RelayerPluginFunctionFn invoke;
} RelayerPluginFunction;

/* 插件信息表 —— 插件以 static const 提供，宿主只读
 * size            必填，sizeof(RelayerPluginInfo)
 * abi_version     必填，RELAYER_PLUGIN_ABI_VERSION
 * name            必填，UTF-8，插件下拉框显示名
 * version         可选，UTF-8，可为 NULL
 * author          可选，UTF-8，可为 NULL
 * description     可选，UTF-8，插件简介，可为 NULL
 * functions       必填，指向静态函数表，非 NULL
 * function_count  必填，functions 元素个数，> 0
 */
typedef struct RelayerPluginInfo {
    uint32_t size;
    uint32_t abi_version;
    const char* name;
    const char* version;
    const char* author;
    const char* description;
    const RelayerPluginFunction* functions;
    uint32_t function_count;
} RelayerPluginInfo;

/* 宿主用 QLibrary::resolve 按符号名解析以下 C 函数（无名字修饰） */
typedef uint32_t (*RelayerPluginAbiFn)(void);
typedef const RelayerPluginInfo* (*RelayerPluginInfoFn)(void);
typedef int (*RelayerPluginInitFn)(void);
typedef void (*RelayerPluginShutdownFn)(void);

/* 必选：返回 ABI 版本，宿主第一个调用，用于拒绝不兼容的 DLL */
RELAYER_PLUGIN_API uint32_t relayer_plugin_abi(void);

/* 必选：返回静态信息表（包含全部功能函数） */
RELAYER_PLUGIN_API const RelayerPluginInfo* relayer_plugin_info(void);

/* 可选：加载成功后调用一次；返回 0 表示成功，非 0 则宿主立即卸载 */
RELAYER_PLUGIN_API int relayer_plugin_init(void);

/* 可选：卸载前调用一次，用于释放插件自身资源 */
RELAYER_PLUGIN_API void relayer_plugin_shutdown(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RELAYER_PLUGIN_API_H */

/* ============================================================================
 * 完整示例（注释形式）—— 对应实际文件 plugins/example/example_plugin.cpp
 * 展示：3 个功能函数、输出/进度回调封装、输入校验、协作取消轮询、静态信息表与导出。
 * ----------------------------------------------------------------------------
#define RELAYER_PLUGIN_BUILD
#include "plugin_api.h"

#include <chrono>
#include <string>
#include <string_view>
#include <thread>

namespace {

void emitText(const RelayerPluginContext* ctx, std::string_view text)
{
    if (ctx && ctx->emit_output && !text.empty())
        ctx->emit_output(ctx->user_data, text.data(), text.size());
}

bool isCancelled(const RelayerPluginContext* ctx)
{
    return ctx && ctx->is_cancelled && ctx->is_cancelled(ctx->user_data) != 0;
}

void reportProgress(const RelayerPluginContext* ctx, int percent, std::string_view text)
{
    if (ctx && ctx->report_progress)
        ctx->report_progress(ctx->user_data, percent, text.data(), text.size());
}

int echo(const RelayerPluginContext* ctx)
{
    if (!ctx || ctx->size < sizeof(RelayerPluginContext) || !ctx->input)
        return RELAYER_PLUGIN_ERR_INVALID_ARG;
    emitText(ctx, std::string_view(ctx->input, ctx->input_length));
    reportProgress(ctx, 100, "完成");
    return RELAYER_PLUGIN_OK;
}

int textStats(const RelayerPluginContext* ctx)
{
    if (!ctx || ctx->size < sizeof(RelayerPluginContext) || !ctx->input)
        return RELAYER_PLUGIN_ERR_INVALID_ARG;
    const std::string_view text(ctx->input, ctx->input_length);
    size_t lines = text.empty() ? 0 : 1;
    size_t words = 0;
    bool inWord = false;
    for (char c : text) {
        if (c == '\n')
            ++lines;
        const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r';
        if (!space && !inWord) {
            ++words;
            inWord = true;
        } else if (space) {
            inWord = false;
        }
    }
    emitText(ctx, "字节数：" + std::to_string(text.size())
                 + "  行数：" + std::to_string(lines)
                 + "  词数：" + std::to_string(words));
    reportProgress(ctx, 100, "统计完成");
    return RELAYER_PLUGIN_OK;
}

int countdown(const RelayerPluginContext* ctx)
{
    if (!ctx || ctx->size < sizeof(RelayerPluginContext) || !ctx->input)
        return RELAYER_PLUGIN_ERR_INVALID_ARG;
    const std::string_view text(ctx->input, ctx->input_length);
    int seconds = 10;
    try {
        seconds = std::stoi(std::string(text));
    } catch (...) {
        emitText(ctx, "输入不是整数，使用默认 10 秒");
    }
    if (seconds < 1)
        seconds = 1;
    if (seconds > 60)
        seconds = 60;

    for (int i = seconds; i >= 1; --i) {
        const std::string line = "倒计时：" + std::to_string(i) + " 秒（可点击「终止」）";
        emitText(ctx, line);
        reportProgress(ctx, (seconds - i) * 100 / seconds, line);
        for (int tick = 0; tick < 10; ++tick) {
            if (isCancelled(ctx)) {
                emitText(ctx, "已收到取消请求，提前退出");
                return RELAYER_PLUGIN_ERR_CANCELLED;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
    emitText(ctx, "倒计时结束");
    reportProgress(ctx, 100, "倒计时结束");
    return RELAYER_PLUGIN_OK;
}

const RelayerPluginFunction kFunctions[] = {
    { "echo",
      "将输入文本原样输出到输出框，用于验证插件加载与调用链路。",
      "任意文本",
      &echo },
    { "text_stats",
      "统计输入文本的字节数、行数与词数（空白分隔），纯本地计算。",
      "一段文本",
      &textStats },
    { "countdown",
      "演示可取消的耗时任务：按输入秒数倒数，每秒输出并上报进度，轮询终止标志。",
      "秒数（1~60，留空或非法时默认 10）",
      &countdown },
};

const RelayerPluginInfo kInfo = {
    sizeof(RelayerPluginInfo),
    RELAYER_PLUGIN_ABI_VERSION,
    "示例插件",
    "1.0.0",
    "relayer",
    "演示 relayer 纯 C 插件接口：文本处理与可取消的耗时任务。",
    kFunctions,
    static_cast<uint32_t>(sizeof(kFunctions) / sizeof(kFunctions[0])),
};

} // namespace

extern "C" {

RELAYER_PLUGIN_API uint32_t relayer_plugin_abi(void)
{
    return RELAYER_PLUGIN_ABI_VERSION;
}

RELAYER_PLUGIN_API const RelayerPluginInfo* relayer_plugin_info(void)
{
    return &kInfo;
}

RELAYER_PLUGIN_API int relayer_plugin_init(void)
{
    return RELAYER_PLUGIN_OK;
}

RELAYER_PLUGIN_API void relayer_plugin_shutdown(void)
{
}

} // extern "C"
 * ========================================================================== */
