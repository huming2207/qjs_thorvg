#include "qjs_manager.hpp"
#include "qjs_thorvg.hpp"

#include <cstdint>
#include <cstdlib>
#include <limits>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wignored-qualifiers"
#include "thorvg_capi.h"
#pragma GCC diagnostic pop

// ThorVG 1.0.1 supplies global scalar new/delete backed by malloc/free, but it
// omits the array, nothrow, and sized-delete companions used by GCC 15. Without
// these matching overloads libstdc++ contributes a second scalar new/delete and
// the final link fails with duplicate definitions.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsized-deallocation"
void* operator new[](const std::size_t size)
{
    return std::malloc(size);
}

void* operator new(const std::size_t size, const std::nothrow_t&) noexcept
{
    return std::malloc(size);
}

void operator delete(void* pointer, const std::size_t) noexcept
{
    std::free(pointer);
}

void operator delete(void* pointer, const std::nothrow_t&) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer) noexcept
{
    std::free(pointer);
}

void operator delete[](void* pointer, const std::size_t) noexcept
{
    std::free(pointer);
}
#pragma GCC diagnostic pop

namespace {

constexpr char kTag[] = "qjs_manager";
constexpr std::uint32_t kQuickJsHeapCaps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
constexpr unsigned kThorVgWorkerThreads = 0U;

void* qjs_psram_calloc(void*, std::size_t count, std::size_t size) noexcept
{
    if (count == 0U || size == 0U || count > std::numeric_limits<std::size_t>::max() / size) {
        return nullptr;
    }
    return heap_caps_calloc(count, size, kQuickJsHeapCaps);
}

void* qjs_psram_malloc(void*, std::size_t size) noexcept
{
    if (size == 0U) {
        return nullptr;
    }
    return heap_caps_malloc(size, kQuickJsHeapCaps);
}

void qjs_psram_free(void*, void* pointer) noexcept
{
    heap_caps_free(pointer);
}

void* qjs_psram_realloc(void*, void* pointer, std::size_t size) noexcept
{
    return heap_caps_realloc(pointer, size, kQuickJsHeapCaps);
}

std::size_t qjs_psram_usable_size(const void* pointer) noexcept
{
    if (pointer == nullptr) {
        return 0U;
    }
    return heap_caps_get_allocated_size(const_cast<void*>(pointer));
}

constexpr JSMallocFunctions kPsramAllocator {
    .js_calloc = qjs_psram_calloc,
    .js_malloc = qjs_psram_malloc,
    .js_free = qjs_psram_free,
    .js_realloc = qjs_psram_realloc,
    .js_malloc_usable_size = qjs_psram_usable_size,
};

}  // namespace

QjsManager& QjsManager::instance() noexcept
{
    static QjsManager manager;
    return manager;
}

QjsManager::~QjsManager()
{
    shutdown();
}

bool QjsManager::initialize(
    const std::size_t memory_limit_bytes,
    const std::size_t max_stack_bytes) noexcept
{
    if (is_initialized()) {
        if (!is_owner_task()) {
            ESP_LOGE(kTag, "QuickJS is already owned by another FreeRTOS task");
            return false;
        }
        return true;
    }

    if (memory_limit_bytes == 0U || max_stack_bytes == 0U) {
        ESP_LOGE(kTag, "QuickJS memory and stack limits must be nonzero");
        return false;
    }

    const std::size_t psram_total = heap_caps_get_total_size(kQuickJsHeapCaps);
    const std::size_t psram_free = heap_caps_get_free_size(kQuickJsHeapCaps);
    if (psram_total == 0U) {
        ESP_LOGE(kTag, "PSRAM is unavailable; QuickJS requires configured 8-bit PSRAM");
        return false;
    }

    ESP_LOGI(
        kTag,
        "Starting QuickJS in PSRAM (free=%zu, largest=%zu, limit=%zu)",
        psram_free,
        heap_caps_get_largest_free_block(kQuickJsHeapCaps),
        memory_limit_bytes);

    runtime_ = JS_NewRuntime2(&kPsramAllocator, nullptr);
    if (runtime_ == nullptr) {
        ESP_LOGE(kTag, "JS_NewRuntime2 failed while allocating from PSRAM");
        return false;
    }

    JS_SetMemoryLimit(runtime_, memory_limit_bytes);
    JS_SetMaxStackSize(runtime_, max_stack_bytes);
    JS_SetCanBlock(runtime_, false);

    context_ = JS_NewContext(runtime_);
    if (context_ == nullptr) {
        ESP_LOGE(kTag, "JS_NewContext failed while allocating from PSRAM");
        JS_FreeRuntime(runtime_);
        runtime_ = nullptr;
        return false;
    }

    const Tvg_Result thorvg_result = tvg_engine_init(kThorVgWorkerThreads);
    if (thorvg_result != TVG_RESULT_SUCCESS) {
        ESP_LOGE(kTag, "tvg_engine_init failed with result %d", static_cast<int>(thorvg_result));
        JS_FreeContext(context_);
        context_ = nullptr;
        JS_FreeRuntime(runtime_);
        runtime_ = nullptr;
        return false;
    }
    thorvg_initialized_ = true;

    if (!QjsThorvg::instance().initialize(context_)) {
        ESP_LOGE(kTag, "Failed to install the ui.* QuickJS bindings");
        (void)tvg_engine_term();
        thorvg_initialized_ = false;
        JS_FreeContext(context_);
        context_ = nullptr;
        JS_FreeRuntime(runtime_);
        runtime_ = nullptr;
        return false;
    }

    owner_task_ = xTaskGetCurrentTaskHandle();

    std::uint32_t thorvg_major = 0U;
    std::uint32_t thorvg_minor = 0U;
    std::uint32_t thorvg_micro = 0U;
    const char* thorvg_version = nullptr;
    (void)tvg_engine_version(&thorvg_major, &thorvg_minor, &thorvg_micro, &thorvg_version);
    ESP_LOGI(
        kTag,
        "QuickJS initialized; ThorVG %s initialized with %u worker threads",
        thorvg_version != nullptr ? thorvg_version : "<unknown>",
        kThorVgWorkerThreads);
    return true;
}

void QjsManager::shutdown() noexcept
{
    if (runtime_ == nullptr && !thorvg_initialized_) {
        context_ = nullptr;
        owner_task_ = nullptr;
        return;
    }

    if (!is_owner_task()) {
        ESP_LOGE(kTag, "Refusing to shut down QuickJS from a non-owner task");
        return;
    }

    QjsThorvg::instance().shutdown();

    if (context_ != nullptr) {
        JS_FreeContext(context_);
        context_ = nullptr;
    }
    JS_FreeRuntime(runtime_);
    runtime_ = nullptr;

    if (thorvg_initialized_) {
        const Tvg_Result result = tvg_engine_term();
        if (result != TVG_RESULT_SUCCESS) {
            ESP_LOGW(kTag, "tvg_engine_term failed with result %d", static_cast<int>(result));
        }
        thorvg_initialized_ = false;
    }

    owner_task_ = nullptr;
    ESP_LOGI(kTag, "QuickJS and ThorVG shut down");
}

bool QjsManager::evaluate(const std::string_view source, const char* const filename) noexcept
{
    if (!is_initialized()) {
        ESP_LOGE(kTag, "Cannot evaluate JavaScript before initialization");
        return false;
    }
    if (!is_owner_task()) {
        ESP_LOGE(kTag, "Cannot evaluate JavaScript from a non-owner task");
        return false;
    }
    if (filename == nullptr) {
        ESP_LOGE(kTag, "JavaScript filename must not be null");
        return false;
    }

    JSValue result = JS_Eval(
        context_, source.data(), source.size(), filename, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_STRICT);
    if (JS_IsException(result)) {
        JS_FreeValue(context_, result);
        log_exception(context_);
        return false;
    }

    JS_FreeValue(context_, result);
    return true;
}

int QjsManager::execute_pending_jobs(const std::size_t max_jobs) noexcept
{
    if (!is_initialized()) {
        ESP_LOGE(kTag, "Cannot execute jobs before QuickJS initialization");
        return -1;
    }
    if (!is_owner_task()) {
        ESP_LOGE(kTag, "Cannot execute jobs from a non-owner task");
        return -1;
    }

    std::size_t jobs_run = 0U;
    while (jobs_run < max_jobs && JS_IsJobPending(runtime_)) {
        JSContext* job_context = nullptr;
        const int result = JS_ExecutePendingJob(runtime_, &job_context);
        if (result < 0) {
            log_exception(job_context != nullptr ? job_context : context_);
            return -1;
        }
        if (result == 0) {
            break;
        }
        ++jobs_run;
    }

    return static_cast<int>(jobs_run);
}

bool QjsManager::is_owner_task() const noexcept
{
    return owner_task_ != nullptr && owner_task_ == xTaskGetCurrentTaskHandle();
}

void QjsManager::log_exception(JSContext* const context) noexcept
{
    if (context == nullptr) {
        ESP_LOGE(kTag, "JavaScript exception without a context");
        return;
    }

    JSValue exception = JS_GetException(context);
    const char* message = JS_ToCString(context, exception);
    ESP_LOGE(kTag, "JavaScript exception: %s", message != nullptr ? message : "<unprintable>");
    if (message != nullptr) {
        JS_FreeCString(context, message);
    }

    if (JS_IsError(exception)) {
        JSValue stack = JS_GetPropertyStr(context, exception, "stack");
        if (!JS_IsUndefined(stack)) {
            const char* stack_text = JS_ToCString(context, stack);
            if (stack_text != nullptr) {
                ESP_LOGE(kTag, "%s", stack_text);
                JS_FreeCString(context, stack_text);
            }
        }
        JS_FreeValue(context, stack);
    }

    JS_FreeValue(context, exception);
}
