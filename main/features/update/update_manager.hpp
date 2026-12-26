#pragma once

#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>

#include "app_info.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "psa/crypto.h"

#include "update_public_key.h"
#include "update_signature.h"

#if defined(CONFIG_APP_ENABLE_COPROCESSOR_OTA)
    #include "features/hosted/hosted_ota.hpp"
#endif

// Firmware update from the browser. One file (tools/deploy.py, espressynth-<image>-<version>.update)
// holds firmware, web files and the ESP32-C6 firmware:
//
//   "ESYNUPD1" | header length (uint32, little endian) | header (JSON) | the parts, in header order
//
// Firmware and web files go into the slot that is not running (partitions.csv: ota_0 + www_0,
// ota_1 + www_1), so until the very last step the device keeps what it has. The first sector of the
// firmware is written last: a half written slot never looks like a valid "previous version".
// The new firmware has to report a healthy start (SafeStart.cpp); any reset before that makes the
// bootloader start the old one again (CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE).
//
// Signature: the header may end with the member "sig", an ECDSA P-256 signature over the header
// without that member (the exact bytes: update_signature.h). The header names the SHA-256 of every
// part, so the signature covers the whole file. A file signed with the key of this firmware
// (update_public_key.h) is installed for everyone who may use the web API. Any other file - not
// signed, signed with another key, or any file at all when this firmware has no key - is installed
// only if the caller says so (allow_unsigned): the web API does for a user who is logged in with
// the device password. Firmware from before the signature ignores the member.
namespace Feature::Update {

constexpr const char *TAG = "Update";
constexpr char kMagic[8] = {'E', 'S', 'Y', 'N', 'U', 'P', 'D', '1'};
constexpr size_t kMaxHeader = 2048;
constexpr size_t kSector = 4096;
constexpr size_t kEraseBlock = 64 * 1024;
constexpr int kReceiveRetries = 3; // times the server's receive timeout (5 s)

// Shown on the touch display: -1 = no update, 0..100 = percent written, kRestarting = done.
constexpr int kRestarting = 101;
inline std::atomic<int> g_progress{-1};

inline const esp_partition_t *other_slot() { return esp_ota_get_next_update_partition(nullptr); }

inline const esp_partition_t *www_of(const esp_partition_t *app)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                    app->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ? "www_1" : "www_0");
}

/** @brief True until a freshly updated firmware has reported a healthy start. */
inline bool pending_verify()
{
    esp_ota_img_states_t state;
    return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
           state == ESP_OTA_IMG_PENDING_VERIFY;
}

/** @brief True if the firmware in the other slot was started and given up by the bootloader. */
inline bool other_failed()
{
    esp_ota_img_states_t state;
    const esp_partition_t *slot = other_slot();
    return slot != nullptr && esp_ota_get_state_partition(slot, &state) == ESP_OK &&
           (state == ESP_OTA_IMG_ABORTED || state == ESP_OTA_IMG_INVALID);
}

/** @brief Reads the AppInfo of the firmware in the other slot; false if there is no complete one. */
inline bool other_info(AppInfo *info)
{
    const esp_partition_t *slot = other_slot();
    uint8_t magic = 0;
    if (slot == nullptr || esp_partition_read(slot, 0, &magic, 1) != ESP_OK || magic != ESP_IMAGE_HEADER_MAGIC) return false;
    // The linker puts AppInfo right behind esp_app_desc_t, which starts the first segment.
    constexpr size_t offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
    if (esp_partition_read(slot, offset, info, sizeof(*info)) != ESP_OK) return false;
    if (memcmp(info->magic, kAppInfo.magic, sizeof(info->magic)) != 0) return false;
    info->version[sizeof(info->version) - 1] = '\0';
    return true;
}

/** @brief ESP-Hosted version the C6 runs; without an answer the one this firmware expects. */
inline void c6_version(char *out, size_t out_size)
{
    snprintf(out, out_size, "%s", kAppInfo.hosted);
#if defined(CONFIG_APP_ENABLE_COPROCESSOR_OTA)
    esp_hosted_coprocessor_fwver_t v{};
    if (esp_hosted_get_coprocessor_fwversion(&v) == ESP_OK)
        snprintf(out, out_size, "%" PRIu32 ".%" PRIu32 ".%" PRIu32, v.major1, v.minor1, v.patch1);
#endif
}

/** @brief receive_update() returns this very pointer for a file without a signature of this firmware's key. */
inline constexpr const char *kNotSigned = "this update file is not signed for this device";

namespace detail {

// True if the header carries a signature (update_signature.h) made with the key of this firmware.
inline bool signed_by_firmware_key(const char *header, size_t length)
{
    size_t signed_length = 0;
    uint8_t signature_bytes[signature::kSize];
    if (!kHasPublicKey || !signature::split(header, length, signed_length, signature_bytes)) return false;

    // SHA-256 over the header as it was signed: without the member, with its closing brace.
    uint8_t digest[32];
    size_t digest_size = 0;
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) return false;
    const bool hashed = psa_hash_update(&hash, reinterpret_cast<const uint8_t *>(header), signed_length) == PSA_SUCCESS &&
                        psa_hash_update(&hash, reinterpret_cast<const uint8_t *>("}"), 1) == PSA_SUCCESS &&
                        psa_hash_finish(&hash, digest, sizeof(digest), &digest_size) == PSA_SUCCESS &&
                        digest_size == sizeof(digest);
    psa_hash_abort(&hash);
    if (!hashed) return false;

    psa_key_attributes_t attributes = psa_key_attributes_init();
    psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attributes, 256);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    mbedtls_svc_key_id_t key = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attributes, kPublicKey, sizeof(kPublicKey), &key) != PSA_SUCCESS) return false;
    const bool valid = psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), digest, sizeof(digest), signature_bytes,
                                       sizeof(signature_bytes)) == PSA_SUCCESS;
    psa_destroy_key(key);
    return valid;
}

inline bool receive(httpd_req_t *req, void *out, size_t size)
{
    auto *p = static_cast<char *>(out);
    int timeouts = 0;
    while (size > 0) {
        const int got = httpd_req_recv(req, p, size);
        if (got == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts <= kReceiveRetries) continue;
        if (got <= 0) return false;
        timeouts = 0;
        p += got;
        size -= static_cast<size_t>(got);
    }
    return true;
}

struct Part {
    const esp_partition_t *target = nullptr; // nullptr: received and checked, but not written
    size_t size = 0;
    uint8_t sha256[32] = {};
    bool first_sector_last = false;
};

inline bool parse_hash(const char *hex, uint8_t (&out)[32])
{
    if (hex == nullptr || strlen(hex) != 64) return false;
    for (size_t i = 0; i < sizeof(out); ++i) {
        unsigned value;
        if (sscanf(hex + 2 * i, "%2x", &value) != 1) return false;
        out[i] = static_cast<uint8_t>(value);
    }
    return true;
}

struct Session {
    httpd_req_t *req;
    uint8_t *buffer;       // one sector, internal RAM (flash writes)
    uint8_t *first_sector; // of the firmware
    size_t total, done = 0;

    // Returns nullptr or what went wrong.
    const char *receive_part(const Part &part)
    {
        psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
        if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) return "internal error (hash)";
        const char *error = nullptr;
        for (size_t offset = 0; offset < part.size && error == nullptr;) {
            const size_t length = std::min(kSector, part.size - offset);
            if (!receive(req, buffer, length)) {
                error = "the connection was interrupted";
                break;
            }
            psa_hash_update(&hash, buffer, length);
            if (part.target != nullptr) {
                if (offset % kEraseBlock == 0 &&
                    esp_partition_erase_range(part.target, offset, std::min<size_t>(kEraseBlock, part.target->size - offset)) != ESP_OK)
                    error = "flash error";
                if (part.first_sector_last && offset == 0) memcpy(first_sector, buffer, length);
                else if (error == nullptr && esp_partition_write(part.target, offset, buffer, length) != ESP_OK)
                    error = "flash error";
            }
            offset += length;
            done += length;
            g_progress.store(static_cast<int>(done * 100 / total));
        }
        uint8_t digest[32];
        size_t digest_size = 0;
        if (error == nullptr && (psa_hash_finish(&hash, digest, sizeof(digest), &digest_size) != PSA_SUCCESS ||
                                 memcmp(digest, part.sha256, sizeof(digest)) != 0))
            error = "the file is damaged (checksum)";
        psa_hash_abort(&hash);
        // The file leaves out the empty end of a file system image, it must be empty in flash too.
        const size_t erased = (part.size + kEraseBlock - 1) / kEraseBlock * kEraseBlock;
        if (error == nullptr && part.target != nullptr && erased < part.target->size &&
            part.target->type == ESP_PARTITION_TYPE_DATA &&
            esp_partition_erase_range(part.target, erased, part.target->size - erased) != ESP_OK)
            error = "flash error";
        return error;
    }
};

inline const char *read_header(httpd_req_t *req, char *json, Part (&parts)[3], size_t *total, bool allow_unsigned)
{
    char magic[sizeof(kMagic)];
    uint8_t raw_length[4];
    if (!receive(req, magic, sizeof(magic)) || !receive(req, raw_length, sizeof(raw_length)))
        return "this is not an Espressynth update file";
    const uint32_t length = raw_length[0] | raw_length[1] << 8 | raw_length[2] << 16 | static_cast<uint32_t>(raw_length[3]) << 24;
    if (memcmp(magic, kMagic, sizeof(magic)) != 0 || length >= kMaxHeader || !receive(req, json, length))
        return "this is not an Espressynth update file";
    json[length] = '\0';

    // Before anything in the header is believed or written.
    if (!signed_by_firmware_key(json, length)) {
        if (!allow_unsigned) return kNotSigned;
        ESP_LOGW(TAG, "Update without a signature of this firmware's key, installed for a logged in user");
    }

    cJSON *root = cJSON_Parse(json);
    const auto text = [root](const char *key) {
        const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, key));
        return value != nullptr ? value : "";
    };
    const char *error = nullptr;
    if (strcmp(text("board"), kAppInfo.board) != 0) error = "this update is for another board";
    else if (strcmp(text("chip"), kAppInfo.chip) != 0) error = "this update is for another ESP32-P4 chip version";

    const esp_partition_t *slot = other_slot();
    const esp_partition_t *targets[3] = {
        slot, slot != nullptr ? www_of(slot) : nullptr,
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "slave_fw")};
    const char *const names[3] = {"app", "www", "c6"};
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "parts");
    if (error == nullptr && cJSON_GetArraySize(list) != 3) error = "the update file is incomplete";
    *total = 0;
    for (int i = 0; i < 3 && error == nullptr; ++i) {
        const cJSON *item = cJSON_GetArrayItem(list, i);
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "name"));
        const cJSON *size = cJSON_GetObjectItemCaseSensitive(item, "size");
        if (name == nullptr || strcmp(name, names[i]) != 0 || !cJSON_IsNumber(size) || size->valuedouble < 1 ||
            !parse_hash(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "sha256")), parts[i].sha256))
            error = "the update file is incomplete";
        else if (targets[i] == nullptr) error = "this device has no room for updates";
        else if (size->valuedouble > targets[i]->size) error = "the update is too large for this device";
        else {
            parts[i].target = targets[i];
            parts[i].size = static_cast<size_t>(size->valuedouble);
            *total += parts[i].size;
        }
    }
    if (error == nullptr) {
        parts[0].first_sector_last = true;
        if (sizeof(kMagic) + 4 + length + *total != req->content_len) error = "the update file is incomplete";
        // The C6 image is only needed (and pushed at the next start) for another ESP-Hosted version.
        char running[16];
        c6_version(running, sizeof(running));
        if (strcmp(text("hosted"), running) == 0) parts[2].target = nullptr;
    }
    cJSON_Delete(root);
    return error;
}

} // namespace detail

/**
 * @brief Receives an update file and makes the other slot the one to start. The caller mutes the
 *        audio, saves what is pending and restarts. nullptr = done, otherwise what went wrong; the
 *        running version stays the one to start then. allow_unsigned: also a file without a
 *        signature of this firmware's key (else kNotSigned).
 */
inline const char *receive_update(httpd_req_t *req, bool allow_unsigned)
{
    if (pending_verify()) return "the device has just been updated and is still starting";
    if (psa_crypto_init() != PSA_SUCCESS) return "internal error (hash)";
    // Internal RAM: the buffers are written to flash.
    auto *buffer = static_cast<uint8_t *>(heap_caps_malloc(kSector, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    auto *first_sector = static_cast<uint8_t *>(heap_caps_malloc(kSector, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const char *error = buffer == nullptr || first_sector == nullptr ? "out of memory" : nullptr;
    detail::Part parts[3];
    size_t total = 0;
    static_assert(kMaxHeader <= kSector);
    if (error == nullptr) error = detail::read_header(req, reinterpret_cast<char *>(buffer), parts, &total, allow_unsigned);
    if (error == nullptr) {
        g_progress.store(0);
        detail::Session session{.req = req, .buffer = buffer, .first_sector = first_sector, .total = total};
        for (const detail::Part &part : parts)
            if ((error = session.receive_part(part)) != nullptr) break;
        if (error == nullptr) {
            memcpy(buffer, first_sector, kSector);
            if (esp_partition_write(parts[0].target, 0, buffer, std::min(kSector, parts[0].size)) != ESP_OK) error = "flash error";
            else if (esp_ota_set_boot_partition(parts[0].target) != ESP_OK) error = "the firmware in the file is not valid";
        }
    }
    heap_caps_free(buffer);
    heap_caps_free(first_sector);
    if (error != nullptr) ESP_LOGE(TAG, "Update rejected: %s", error);
    else ESP_LOGI(TAG, "Update written to %s", parts[0].target->label);
    g_progress.store(error != nullptr ? -1 : kRestarting);
    return error;
}

/** @brief Makes the version in the other slot the one to start. nullptr = done. */
inline const char *select_previous()
{
    AppInfo info;
    if (pending_verify()) return "the device has just been updated and is still starting";
    if (!other_info(&info) || other_failed()) return "there is no previous version";
    if (esp_ota_set_boot_partition(other_slot()) != ESP_OK) return "the previous version is damaged";
    g_progress.store(kRestarting);
    return nullptr;
}

} // namespace Feature::Update
