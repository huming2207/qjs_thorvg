#pragma once

#include <cstddef>
#include <string_view>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "quickjs.h"

class QjsManager final {
public:
    static constexpr std::size_t kDefaultMemoryLimitBytes = 2U * 1024U * 1024U;
    static constexpr std::size_t kDefaultMaxStackBytes = 24U * 1024U;

    [[nodiscard]] static QjsManager& instance() noexcept;

    QjsManager(const QjsManager&) = delete;
    QjsManager& operator=(const QjsManager&) = delete;
    QjsManager(QjsManager&&) = delete;
    QjsManager& operator=(QjsManager&&) = delete;

    [[nodiscard]] bool initialize(
        std::size_t memory_limit_bytes = kDefaultMemoryLimitBytes,
        std::size_t max_stack_bytes = kDefaultMaxStackBytes) noexcept;
    void shutdown() noexcept;

    [[nodiscard]] bool evaluate(
        std::string_view source,
        const char* filename = "<eval>") noexcept;

    // Returns the number of jobs run, or -1 after logging a JavaScript exception.
    [[nodiscard]] int execute_pending_jobs(std::size_t max_jobs = 16U) noexcept;

    [[nodiscard]] bool is_initialized() const noexcept { return context_ != nullptr; }
    [[nodiscard]] bool is_thorvg_initialized() const noexcept { return thorvg_initialized_; }
    [[nodiscard]] JSRuntime* runtime() noexcept { return runtime_; }
    [[nodiscard]] JSContext* context() noexcept { return context_; }

private:
    QjsManager() noexcept = default;
    ~QjsManager();

    [[nodiscard]] bool is_owner_task() const noexcept;
    static void log_exception(JSContext* context) noexcept;

    JSRuntime* runtime_ = nullptr;
    JSContext* context_ = nullptr;
    bool thorvg_initialized_ = false;
    TaskHandle_t owner_task_ = nullptr;
};
