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
