#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "esp_app_desc.h"
#include "esp_core_dump.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"

#include "version.h"

/// What ended the last run, if that was not on purpose: read at boot from the reset reason and the core dump in the
/// "coredump" partition, kept in NVS until the next crash or until it is deleted.
namespace Feature::Crash {

struct Report {
    uint32_t pc, ra, cause, address;
    bool seen;       // the hint was closed
    bool has_dump;   // the core dump in flash belongs to this report
    bool processor;  // pc, ra, cause and address are valid
    char title[48];
    char detail[128]; // message of an assertion or abort, or the kind of exception
    char task[16];
    char version[48]; // firmware that crashed
};

namespace detail {
constexpr const char *kNamespace = "crash", *kReportKey = "report", *kVersionKey = "running";
inline Report s_report{};
inline std::atomic<bool> s_present{false}, s_dirty{false};
inline bool s_fresh = false;

inline const char *title(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_PANIC: return "The firmware crashed";
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT: return "The firmware hung (watchdog)";
        case ESP_RST_CPU_LOCKUP: return "The processor locked up";
        case ESP_RST_BROWNOUT:
        case ESP_RST_PWR_GLITCH: return "The supply voltage was too low";
        default: return nullptr;
    }
}

inline const char *exception(uint32_t cause) {
    switch (cause) {
        case 0: case 1: return "Jump to an invalid address";
        case 2: return "Invalid instruction";
        case 4: case 5: return "Read from an invalid address";
        case 6: case 7: return "Write to an invalid address";
        case 27: return "Stack overflow";
        default: return "";
    }
}

inline void read_dump() {
    if (esp_core_dump_image_check() != ESP_OK) return;
    s_report.has_dump = true;
    auto *summary = static_cast<esp_core_dump_summary_t *>(malloc(sizeof(esp_core_dump_summary_t)));
    if (summary != nullptr && esp_core_dump_get_summary(summary) == ESP_OK) {
        s_report.processor = true;
        s_report.pc = summary->exc_pc;
        s_report.ra = summary->ex_info.ra;
        s_report.cause = summary->ex_info.mcause;
        s_report.address = summary->ex_info.mtval;
        snprintf(s_report.task, sizeof(s_report.task), "%.15s", summary->exc_task);
        snprintf(s_report.detail, sizeof(s_report.detail), "%s", exception(s_report.cause));
    }
    free(summary);
    char reason[sizeof(s_report.detail)] = {};
    if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK && reason[0] != '\0')
        snprintf(s_report.detail, sizeof(s_report.detail), "%s", reason);
}

inline void store(nvs_handle_t nvs) {
    esp_err_t err = s_present.load() ? nvs_set_blob(nvs, kReportKey, &s_report, sizeof(s_report)) : nvs_erase_key(nvs, kReportKey);
    if (err == ESP_OK) err = nvs_commit(nvs);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) ESP_LOGW("Crash", "Report not saved: %s", esp_err_to_name(err));
}
} // namespace detail

/** @brief Call once at boot, after NVS and before the audio output starts. */
inline void init() {
    using namespace detail;
    nvs_handle_t nvs = 0;
    if (nvs_open(kNamespace, NVS_READWRITE, &nvs) != ESP_OK) return;

    char running[sizeof(Report::version)], before[sizeof(Report::version)] = {};
    snprintf(running, sizeof(running), "%s (%.32s)", FIRMWARE_VERSION, esp_app_get_description()->version);
    size_t size = sizeof(before);
    if (nvs_get_str(nvs, kVersionKey, before, &size) != ESP_OK) before[0] = '\0';
    if (strcmp(before, running) != 0 && nvs_set_str(nvs, kVersionKey, running) == ESP_OK) nvs_commit(nvs);

    const esp_reset_reason_t reason = esp_reset_reason();
    if (const char *text = title(reason)) {
        s_report = {};
        snprintf(s_report.title, sizeof(s_report.title), "%s", text);
        snprintf(s_report.version, sizeof(s_report.version), "%s", before[0] != '\0' ? before : running);
        if (reason != ESP_RST_BROWNOUT && reason != ESP_RST_PWR_GLITCH) read_dump();
        s_present.store(true);
        s_fresh = true;
        store(nvs);
        ESP_LOGW("Crash", "%s: %s (task %s, pc 0x%08lx)", s_report.title, s_report.detail, s_report.task,
                 static_cast<unsigned long>(s_report.pc));
    } else {
        size = sizeof(s_report);
        s_present.store(nvs_get_blob(nvs, kReportKey, &s_report, &size) == ESP_OK && size == sizeof(s_report));
    }
    nvs_close(nvs);
}

/** @brief nullptr = nothing to report. */
inline const Report *report() { return detail::s_present.load() ? &detail::s_report : nullptr; }

/** @brief The report is about the run right before this one, not an older one. */
inline bool fresh() { return detail::s_fresh; }

/** @brief The hint about it does not come again. Written in the next output pause. */
inline void mark_seen() {
    if (!detail::s_present.load() || detail::s_report.seen) return;
    detail::s_report.seen = true;
    detail::s_dirty.store(true);
}

inline void save_if_changed() {
    if (!detail::s_dirty.exchange(false)) return;
    nvs_handle_t nvs = 0;
    if (nvs_open(detail::kNamespace, NVS_READWRITE, &nvs) != ESP_OK) return;
    detail::store(nvs);
    nvs_close(nvs);
}

/** @brief Forgets the report and erases the core dump: a flash write, only with the output muted. */
inline void remove() {
    if (!detail::s_present.exchange(false)) return;
    detail::s_dirty.store(true);
    save_if_changed();
    if (detail::s_report.has_dump) esp_core_dump_image_erase();
}

} // namespace Feature::Crash
