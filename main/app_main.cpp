#include "qjs_manager.hpp"

#include <cstdint>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace {

constexpr char kTag[] = "app";
constexpr std::uint32_t kQjsTaskStackBytes = 32U * 1024U;
constexpr UBaseType_t kQjsTaskPriority = 5U;

void qjs_task(void*)
{
    auto& qjs = QjsManager::instance();
    if (!qjs.initialize()) {
        ESP_LOGE(kTag, "QuickJS bootstrap failed");
        vTaskDelete(nullptr);
        return;
    }

    constexpr std::string_view bootstrap_script = R"js(
        globalThis.__qjsBootstrapValue = 6 * 7;
        if (globalThis.__qjsBootstrapValue !== 42) {
            throw new Error("QuickJS bootstrap self-test failed");
        }

        for (const name of [
            "createNode", "destroyNode", "insertBefore", "removeChild", "setStyle",
            "setProp", "setText", "replaceText", "uploadTexture", "setImage",
            "setSprite", "setFocus", "loadStyles", "loadFontAtlas", "measureText",
        ]) {
            if (typeof ui[name] !== "function") throw new Error(`Missing ui.${name}`);
        }
        if ("animate" in ui || "cancelAnim" in ui) {
            throw new Error("Animation bindings must not be installed");
        }

        const node = ui.createNode(0);
        ui.setProp(node, 1, 64);
        ui.setProp(node, 2, 32);
        ui.setProp(node, 64, 0xff202020);
        ui.insertBefore(ui.ROOT_ID, node, 0);
        ui.removeChild(ui.ROOT_ID, node);
        ui.insertBefore(ui.ROOT_ID, node, 0);
        ui.destroyNode(node);

        const text = ui.createNode(1);
        ui.setText(text, "first value");
        ui.replaceText(text, "updated without reallocating");
        ui.destroyNode(text);
    )js";

    if (!qjs.evaluate(bootstrap_script, "bootstrap.js")) {
        ESP_LOGE(kTag, "QuickJS bootstrap script failed");
        qjs.shutdown();
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(kTag, "QuickJS bootstrap script completed");

    for (;;) {
        (void)qjs.execute_pending_jobs();
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

}  // namespace

extern "C" void app_main(void)
{
    TaskHandle_t task_handle = nullptr;
    const BaseType_t result = xTaskCreate(
        qjs_task,
        "quickjs",
        kQjsTaskStackBytes,
        nullptr,
        kQjsTaskPriority,
        &task_handle);

    if (result != pdPASS) {
        ESP_LOGE(kTag, "Failed to create the QuickJS task");
    }
}
