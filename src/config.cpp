#include "config.hpp"

#include "gameplay_calibrator.hpp"
#include "gesture_controller.hpp"
#include "main.hpp"
#include "scene_tracker.hpp"

#include "beatsaber-hook/shared/rapidjson/include/rapidjson/document.h"
#include "beatsaber-hook/shared/rapidjson/include/rapidjson/prettywriter.h"
#include "beatsaber-hook/shared/rapidjson/include/rapidjson/stringbuffer.h"
#include "beatsaber-hook/shared/rapidjson/include/rapidjson/filereadstream.h"
#include "beatsaber-hook/shared/rapidjson/include/rapidjson/filewritestream.h"

#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>

namespace {

using SteadyClock = std::chrono::steady_clock;

OffsetConfig g_config{};
bool g_globalConfigTrusted = false;
bool g_activeSlotTrusted = false;
bool g_legacyMigrationPending = false;
HandTweakConfig g_legacyLeft{};
HandTweakConfig g_legacyRight{};

// Independent persistence state for slot files vs global config.json so a global
// toggle save failure retries cleanly without ever persisting an in-flight gesture preview.
bool g_pendingSlotSave = false;
bool g_slotSaveFailed = false;
SteadyClock::time_point g_lastSlotDirtyTime{};

bool g_pendingGlobalSave = false;
bool g_globalSaveFailed = false;
SteadyClock::time_point g_lastGlobalDirtyTime{};

constexpr float kSaveDebounceSec = 0.25f;
constexpr float kSaveRetryBackoffSec = 2.0f;

// ── Field readers & strict validators ───────────────────────────────────

int ReadInt(rapidjson::Value const& obj, char const* key, int fallback) {
    if (!obj.IsObject()) return fallback;
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsInt()) return fallback;
    return it->value.GetInt();
}

bool TryReadRequiredFiniteFloat(rapidjson::Value const& obj, char const* key,
                                float minVal, float maxVal, float& out) {
    if (!obj.IsObject()) return false;
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd() || !it->value.IsNumber()) return false;
    double d = it->value.GetDouble();
    if (!std::isfinite(d) || d < static_cast<double>(minVal) || d > static_cast<double>(maxVal)) {
        return false;
    }
    float f = static_cast<float>(d);
    if (!std::isfinite(f)) return false;
    out = f;
    return true;
}

bool TryReadOptionalFiniteFloat(rapidjson::Value const& obj, char const* key,
                                float minVal, float maxVal, float& out, bool& found) {
    found = false;
    if (!obj.IsObject()) return false;
    auto it = obj.FindMember(key);
    if (it == obj.MemberEnd()) return true;
    if (!it->value.IsNumber()) return false;
    double d = it->value.GetDouble();
    if (!std::isfinite(d) || d < static_cast<double>(minVal) || d > static_cast<double>(maxVal)) {
        return false;
    }
    float f = static_cast<float>(d);
    if (!std::isfinite(f)) return false;
    out = f;
    found = true;
    return true;
}

// Pure-C++ Unity Quaternion.Euler(x, y, z) (intrinsic Z-X-Y / extrinsic qY * qX * qZ),
// safe to call during setup() before il2cpp_functions::Init().
UnityEngine::Quaternion QuatFromUnityEulerDeg(UnityEngine::Vector3 const& eulerDeg) {
    constexpr double kDegToRad = 3.14159265358979323846 / 180.0;
    double hx = static_cast<double>(eulerDeg.x) * kDegToRad * 0.5;
    double hy = static_cast<double>(eulerDeg.y) * kDegToRad * 0.5;
    double hz = static_cast<double>(eulerDeg.z) * kDegToRad * 0.5;
    double cx = std::cos(hx), sx = std::sin(hx);
    double cy = std::cos(hy), sy = std::sin(hy);
    double cz = std::cos(hz), sz = std::sin(hz);
    // q = qY * qX * qZ
    double qx = cy * sx * cz + sy * cx * sz;
    double qy = sy * cx * cz - cy * sx * sz;
    double qz = cy * cx * sz - sy * sx * cz;
    double qw = cy * cx * cz + sy * sx * sz;
    double n = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    if (!(n > 1e-12)) return {0.0f, 0.0f, 0.0f, 1.0f};
    return {
        static_cast<float>(qx / n),
        static_cast<float>(qy / n),
        static_cast<float>(qz / n),
        static_cast<float>(qw / n),
    };
}

int SanitizeLanguage(int lang) {
    return (lang == 0 || lang == 1) ? lang : 1;
}

AdjustmentMode SanitizeAdjustmentMode(int raw) {
    if (raw < static_cast<int>(AdjustmentMode::None) ||
        raw > static_cast<int>(AdjustmentMode::RotationAuto)) {
        return AdjustmentMode::None;
    }
    return static_cast<AdjustmentMode>(raw);
}

ControllerButton SanitizeControllerButton(int raw) {
    if (raw < static_cast<int>(ControllerButton::Trigger) ||
        raw > static_cast<int>(ControllerButton::ThumbstickPress)) {
        return ControllerButton::Trigger;
    }
    return static_cast<ControllerButton>(raw);
}

// Strict hand deserializer: rejects empty objects, missing required fields, wrong JSON types,
// out-of-range offsets (> +-kMaxOffsetMeters), partial quaternions, and zero/degenerate norms.
// Explicitly supports valid legacy Euler-only hand objects (rotX/Y/Z present, rotQ* absent).
bool TryReadHand(rapidjson::Value const& obj, HandTweakConfig& out) {
    if (!obj.IsObject()) return false;

    HandTweakConfig parsed{};
    if (!TryReadRequiredFiniteFloat(obj, "pivotX", -kMaxOffsetMeters, kMaxOffsetMeters, parsed.pivot.x) ||
        !TryReadRequiredFiniteFloat(obj, "pivotY", -kMaxOffsetMeters, kMaxOffsetMeters, parsed.pivot.y) ||
        !TryReadRequiredFiniteFloat(obj, "pivotZ", -kMaxOffsetMeters, kMaxOffsetMeters, parsed.pivot.z) ||
        !TryReadRequiredFiniteFloat(obj, "zOffset", -kMaxOffsetMeters, kMaxOffsetMeters, parsed.zOffset)) {
        return false;
    }

    float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
    bool hasQx = false, hasQy = false, hasQz = false, hasQw = false;
    // Per-component bound [-2.0, 2.0] matches the exact squared-norm envelope n2 <= 4.0 below.
    if (!TryReadOptionalFiniteFloat(obj, "rotQx", -2.0f, 2.0f, qx, hasQx) ||
        !TryReadOptionalFiniteFloat(obj, "rotQy", -2.0f, 2.0f, qy, hasQy) ||
        !TryReadOptionalFiniteFloat(obj, "rotQz", -2.0f, 2.0f, qz, hasQz) ||
        !TryReadOptionalFiniteFloat(obj, "rotQw", -2.0f, 2.0f, qw, hasQw)) {
        return false;
    }
    int const qCount = (hasQx ? 1 : 0) + (hasQy ? 1 : 0) + (hasQz ? 1 : 0) + (hasQw ? 1 : 0);

    float ex = 0.0f, ey = 0.0f, ez = 0.0f;
    bool hasEx = false, hasEy = false, hasEz = false;
    // Accept any finite legacy/display Euler angle (including multi-turn angles such as 450 deg).
    constexpr float kMaxEulerDeg = 1e6f;
    if (!TryReadOptionalFiniteFloat(obj, "rotX", -kMaxEulerDeg, kMaxEulerDeg, ex, hasEx) ||
        !TryReadOptionalFiniteFloat(obj, "rotY", -kMaxEulerDeg, kMaxEulerDeg, ey, hasEy) ||
        !TryReadOptionalFiniteFloat(obj, "rotZ", -kMaxEulerDeg, kMaxEulerDeg, ez, hasEz)) {
        return false;
    }
    int const eCount = (hasEx ? 1 : 0) + (hasEy ? 1 : 0) + (hasEz ? 1 : 0);

    if (qCount == 4) {
        double n2 = static_cast<double>(qx) * qx +
                    static_cast<double>(qy) * qy +
                    static_cast<double>(qz) * qz +
                    static_cast<double>(qw) * qw;
        if (!std::isfinite(n2) || n2 < 1e-6 || n2 > 4.0) {
            return false;
        }
        double invN = 1.0 / std::sqrt(n2);
        parsed.rotation = {
            static_cast<float>(qx * invN),
            static_cast<float>(qy * invN),
            static_cast<float>(qz * invN),
            static_cast<float>(qw * invN),
        };
        if (eCount == 3) {
            parsed.rotationEuler = {ex, ey, ez};
        } else if (eCount != 0) {
            return false;
        }
    } else if (qCount == 0 && eCount == 3) {
        // Explicit legacy Euler-only migration path: convert to unit quaternion immediately.
        parsed.rotationEuler = {ex, ey, ez};
        parsed.rotation = QuatFromUnityEulerDeg(parsed.rotationEuler);
    } else {
        // Missing rotation or partial/corrupted quaternion/Euler fields.
        return false;
    }

    out = parsed;
    return true;
}

void WriteHand(rapidjson::Value& dst, HandTweakConfig const& hand,
               rapidjson::Document::AllocatorType& alloc) {
    dst.SetObject();
    dst.AddMember("pivotX", hand.pivot.x, alloc);
    dst.AddMember("pivotY", hand.pivot.y, alloc);
    dst.AddMember("pivotZ", hand.pivot.z, alloc);
    dst.AddMember("zOffset", hand.zOffset, alloc);
    // Euler (backward compat for older versions)
    dst.AddMember("rotX", hand.rotationEuler.x, alloc);
    dst.AddMember("rotY", hand.rotationEuler.y, alloc);
    dst.AddMember("rotZ", hand.rotationEuler.z, alloc);
    // Quaternion (primary)
    dst.AddMember("rotQx", hand.rotation.x, alloc);
    dst.AddMember("rotQy", hand.rotation.y, alloc);
    dst.AddMember("rotQz", hand.rotation.z, alloc);
    dst.AddMember("rotQw", hand.rotation.w, alloc);
}

// ── File paths & atomic JSON IO ─────────────────────────────────────────

std::string GetGlobalConfigPath() {
    return Configuration::getConfigFilePath(getConfig().info);
}

std::string GetSlotsDir() {
    return getDataDir(getConfig().info) + "slots";
}

std::string GetSlotFilePath(int slot) {
    return GetSlotsDir() + "/slot" + std::to_string(slot) + ".json";
}

void EnsureParentDir(std::string const& filePath) {
    auto slash = filePath.rfind('/');
    if (slash == std::string::npos || slash == 0) return;
    std::string dir = filePath.substr(0, slash);
    if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
        PaperLogger.warn("Failed to mkdir parent dir '{}': errno={}", dir, errno);
    }
}

void EnsureSlotsDir() {
    std::string dataDir = getDataDir(getConfig().info);
    if (!dataDir.empty() && dataDir.back() == '/') dataDir.pop_back();
    ::mkdir(dataDir.c_str(), 0755);  // ignore EEXIST

    std::string slotsDir = GetSlotsDir();
    if (::mkdir(slotsDir.c_str(), 0755) != 0 && errno != EEXIST) {
        PaperLogger.warn("Failed to mkdir slots dir '{}': errno={}", slotsDir, errno);
    }
}

enum class JsonReadResult { Loaded, Missing, Error };

JsonReadResult ReadJsonObjectFile(std::string const& path, rapidjson::Document& outDoc, char const* label) {
    errno = 0;
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        if (errno == ENOENT) {
            return JsonReadResult::Missing;
        }
        PaperLogger.error("Failed to open {} file '{}': errno={}", label, path, errno);
        return JsonReadResult::Error;
    }

    char buf[4096];
    rapidjson::FileReadStream rs(fp, buf, sizeof(buf));
    rapidjson::Document doc;
    doc.ParseStream(rs);
    bool const readErr = (std::ferror(fp) != 0);
    std::fclose(fp);

    if (readErr) {
        PaperLogger.error("I/O error reading {} file '{}'", label, path);
        return JsonReadResult::Error;
    }
    if (doc.HasParseError() || !doc.IsObject()) {
        PaperLogger.error("{} file invalid JSON or non-object: {}", label, path);
        return JsonReadResult::Error;
    }

    outDoc.Swap(doc);
    return JsonReadResult::Loaded;
}

bool WriteJsonDocumentAtomically(std::string const& path, rapidjson::Document const& doc, char const* label) {
    std::string tmpPath = path + ".tmp";

    // Atomic temp-file write + rename so write/close failures never truncate or corrupt
    // the previously persisted JSON file on disk.
    FILE* fp = std::fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        PaperLogger.error("Failed to open {} tmp file for write: {} errno={}", label, tmpPath, errno);
        return false;
    }
    char buf[4096];
    rapidjson::FileWriteStream ws(fp, buf, sizeof(buf));
    rapidjson::PrettyWriter<rapidjson::FileWriteStream> writer(ws);
    bool acceptOk = doc.Accept(writer);
    ws.Flush();
    bool ok = acceptOk && (std::ferror(fp) == 0);
    if (ok && std::fflush(fp) != 0) ok = false;
    if (std::fclose(fp) != 0) ok = false;

    if (!ok) {
        std::remove(tmpPath.c_str());
        PaperLogger.error("Failed writing/closing {} tmp file: {}", label, tmpPath);
        return false;
    }

    if (std::rename(tmpPath.c_str(), path.c_str()) != 0) {
        int err = errno;
        std::remove(tmpPath.c_str());
        PaperLogger.error("Failed renaming {} tmp '{}' -> '{}' errno={}", label, tmpPath, path, err);
        return false;
    }
    return true;
}

bool WriteSlotFileFrom(int slot, HandTweakConfig const& leftCfg, HandTweakConfig const& rightCfg) {
    EnsureSlotsDir();
    std::string path = GetSlotFilePath(slot);

    rapidjson::Document doc;
    doc.SetObject();
    auto& alloc = doc.GetAllocator();

    rapidjson::Value left(rapidjson::kObjectType);
    WriteHand(left, leftCfg, alloc);
    doc.AddMember("left", left, alloc);

    rapidjson::Value right(rapidjson::kObjectType);
    WriteHand(right, rightCfg, alloc);
    doc.AddMember("right", right, alloc);

    return WriteJsonDocumentAtomically(path, doc, "slot");
}

bool WriteSlotFile(int slot) {
    return WriteSlotFileFrom(slot, g_config.left, g_config.right);
}

JsonReadResult ReadSlotFileInto(int slot, HandTweakConfig& outLeft, HandTweakConfig& outRight) {
    std::string path = GetSlotFilePath(slot);
    rapidjson::Document doc;
    auto res = ReadJsonObjectFile(path, doc, "slot");
    if (res != JsonReadResult::Loaded) {
        return res;
    }

    auto leftIt = doc.FindMember("left");
    auto rightIt = doc.FindMember("right");
    if (leftIt == doc.MemberEnd() || !leftIt->value.IsObject() ||
        rightIt == doc.MemberEnd() || !rightIt->value.IsObject()) {
        PaperLogger.error("Slot {} file '{}' missing required 'left'/'right' JSON objects", slot, path);
        return JsonReadResult::Error;
    }

    HandTweakConfig tmpLeft{};
    HandTweakConfig tmpRight{};
    if (!TryReadHand(leftIt->value, tmpLeft) || !TryReadHand(rightIt->value, tmpRight)) {
        PaperLogger.error("Slot {} file '{}' contains invalid/incomplete/out-of-range hand data", slot, path);
        return JsonReadResult::Error;
    }

    outLeft = tmpLeft;
    outRight = tmpRight;
    return JsonReadResult::Loaded;
}

bool WriteGlobalConfigDocument(int activeSlotToWrite, bool includePendingLegacy) {
    std::string cfgPath = GetGlobalConfigPath();
    EnsureParentDir(cfgPath);

    rapidjson::Document doc;
    doc.SetObject();
    auto& alloc = doc.GetAllocator();

    doc.AddMember("enabled", g_config.enabled, alloc);
    doc.AddMember("liveAutoCal", g_config.liveAutoCal, alloc);
    doc.AddMember("adjustmentMode", static_cast<int>(g_config.adjustmentMode), alloc);
    doc.AddMember("assignedButton", static_cast<int>(g_config.assignedButton), alloc);
    doc.AddMember("language", SanitizeLanguage(g_config.language), alloc);
    doc.AddMember("activeSlot", std::clamp(activeSlotToWrite, 1, kSlotCount), alloc);

    if (includePendingLegacy) {
        rapidjson::Value left(rapidjson::kObjectType);
        WriteHand(left, g_legacyLeft, alloc);
        doc.AddMember("left", left, alloc);

        rapidjson::Value right(rapidjson::kObjectType);
        WriteHand(right, g_legacyRight, alloc);
        doc.AddMember("right", right, alloc);
    }

    return WriteJsonDocumentAtomically(cfgPath, doc, "global config");
}

}  // namespace

OffsetConfig& GetTweakConfig() {
    return g_config;
}

bool IsGlobalConfigTrusted() {
    return g_globalConfigTrusted;
}

bool IsActiveSlotTrusted() {
    return g_globalConfigTrusted && g_activeSlotTrusted;
}

bool LastConfigSaveFailed() {
    return g_slotSaveFailed || g_globalSaveFailed;
}

void LoadTweakConfig() {
    g_config = OffsetConfig{};
    g_globalConfigTrusted = false;
    g_activeSlotTrusted = false;
    g_legacyMigrationPending = false;
    g_legacyLeft = HandTweakConfig{};
    g_legacyRight = HandTweakConfig{};
    g_pendingSlotSave = false;
    g_slotSaveFailed = false;
    g_pendingGlobalSave = false;
    g_globalSaveFailed = false;

    std::string cfgPath = GetGlobalConfigPath();
    rapidjson::Document doc;
    auto globalRes = ReadJsonObjectFile(cfgPath, doc, "global config");
    if (globalRes == JsonReadResult::Error) {
        // Existing config.json failed to open/read/parse (or was not a JSON object).
        // Do NOT treat this as a fresh install, do NOT seed slots, and do NOT overwrite
        // any file on disk until a future clean startup succeeds.
        PaperLogger.error(
            "Global config '{}' failed to load; entering read-only fallback mode without overwriting disk",
            cfgPath);
        return;
    }

    bool hadValidLegacyOffsets = false;
    bool hadCorruptLegacyOffsets = false;

    if (globalRes == JsonReadResult::Loaded) {
        auto enabledIt = doc.FindMember("enabled");
        if (enabledIt != doc.MemberEnd() && enabledIt->value.IsBool())
            g_config.enabled = enabledIt->value.GetBool();

        auto liveIt = doc.FindMember("liveAutoCal");
        if (liveIt != doc.MemberEnd() && liveIt->value.IsBool())
            g_config.liveAutoCal = liveIt->value.GetBool();

        g_config.adjustmentMode = SanitizeAdjustmentMode(
            ReadInt(doc, "adjustmentMode", static_cast<int>(AdjustmentMode::None)));
        g_config.assignedButton = SanitizeControllerButton(
            ReadInt(doc, "assignedButton", static_cast<int>(ControllerButton::Trigger)));
        g_config.language = SanitizeLanguage(ReadInt(doc, "language", 1));

        g_config.activeSlot = ReadInt(doc, "activeSlot", 1);
        if (g_config.activeSlot < 1 || g_config.activeSlot > kSlotCount)
            g_config.activeSlot = 1;

        // Require BOTH legacy "left" and "right" hand objects to be present and valid before
        // treating config.json as a valid legacy migration source. A partial/corrupt legacy
        // config must NOT be silently promoted into a trusted slot or stripped on rewrite.
        auto leftIt = doc.FindMember("left");
        auto rightIt = doc.FindMember("right");
        bool const hasAnyLegacyKey = (leftIt != doc.MemberEnd()) || (rightIt != doc.MemberEnd());
        if (hasAnyLegacyKey) {
            HandTweakConfig tmpL{}, tmpR{};
            if (leftIt != doc.MemberEnd() && rightIt != doc.MemberEnd() &&
                TryReadHand(leftIt->value, tmpL) && TryReadHand(rightIt->value, tmpR)) {
                g_config.left = tmpL;
                g_config.right = tmpR;
                g_legacyLeft = tmpL;
                g_legacyRight = tmpR;
                hadValidLegacyOffsets = true;
            } else {
                hadCorruptLegacyOffsets = true;
                PaperLogger.error(
                    "Global config '{}' contains incomplete or invalid legacy 'left'/'right' fields; "
                    "entering read-only fallback mode to protect disk data",
                    cfgPath);
            }
        }
    }

    if (hadCorruptLegacyOffsets) {
        // Leave both global and slot untrusted so corrupt legacy config.json is never overwritten.
        return;
    }

    g_globalConfigTrusted = true;

    HandTweakConfig loadedLeft{};
    HandTweakConfig loadedRight{};
    auto readRes = ReadSlotFileInto(g_config.activeSlot, loadedLeft, loadedRight);

    if (readRes == JsonReadResult::Loaded) {
        g_config.left = loadedLeft;
        g_config.right = loadedRight;
        g_activeSlotTrusted = true;
        g_legacyMigrationPending = false;
        if (globalRes == JsonReadResult::Missing || hadValidLegacyOffsets) {
            SaveGlobalConfigOnly();
        }
    } else if (readRes == JsonReadResult::Missing) {
        PaperLogger.info("Slot {} file missing; seeding (legacy-migration={})",
                         g_config.activeSlot, hadValidLegacyOffsets);
        if (WriteSlotFile(g_config.activeSlot)) {
            g_activeSlotTrusted = true;
            g_legacyMigrationPending = false;
            // Only rewrite config.json (creating it on fresh install or removing legacy left/right)
            // AFTER the new slot file has been atomically written to disk.
            if (globalRes == JsonReadResult::Missing || hadValidLegacyOffsets) {
                SaveGlobalConfigOnly();
            }
        } else {
            g_activeSlotTrusted = false;
            if (hadValidLegacyOffsets) {
                g_legacyMigrationPending = true;
            }
            PaperLogger.error("Failed seeding missing slot {} file; preserving config.json intact",
                              g_config.activeSlot);
        }
    } else {
        // JsonReadResult::Error: existing slot file failed to open/read/parse/validate.
        // Mark active slot untrusted so NO save/switch/export/calibrator path can overwrite disk!
        g_activeSlotTrusted = false;
        if (hadValidLegacyOffsets) {
            g_legacyMigrationPending = true;
        }
        g_pendingSlotSave = false;
        PaperLogger.error("Existing slot {} file failed validation/load; keeping read-only fallback without overwriting disk",
                          g_config.activeSlot);
    }

    PaperLogger.info(
        "Loaded config: globalTrusted={} slotTrusted={} legacyPending={} enabled={} activeSlot={} lang={} "
        "left.pivot=({:.3f},{:.3f},{:.3f}) left.z={:.3f} "
        "left.rot=({:.2f},{:.2f},{:.2f}) "
        "right.pivot=({:.3f},{:.3f},{:.3f}) right.z={:.3f} "
        "right.rot=({:.2f},{:.2f},{:.2f})",
        g_globalConfigTrusted, g_activeSlotTrusted, g_legacyMigrationPending,
        g_config.enabled, g_config.activeSlot, g_config.language,
        g_config.left.pivot.x, g_config.left.pivot.y, g_config.left.pivot.z, g_config.left.zOffset,
        g_config.left.rotationEuler.x, g_config.left.rotationEuler.y, g_config.left.rotationEuler.z,
        g_config.right.pivot.x, g_config.right.pivot.y, g_config.right.pivot.z, g_config.right.zOffset,
        g_config.right.rotationEuler.x, g_config.right.rotationEuler.y, g_config.right.rotationEuler.z);
}

bool SaveGlobalConfigOnly() {
    if (!g_globalConfigTrusted) {
        g_pendingGlobalSave = false;
        g_globalSaveFailed = false;
        PaperLogger.warn("SaveGlobalConfigOnly: skipped (global config untrusted — read-only protection)");
        return false;
    }
    // Write global fields atomically to config.json without touching slot<N>.json.
    // While legacy migration has not completed, keep legacy left/right fields intact in config.json.
    bool ok = WriteGlobalConfigDocument(g_config.activeSlot, g_legacyMigrationPending);
    if (ok) {
        g_pendingGlobalSave = false;
        g_globalSaveFailed = false;
    } else {
        g_pendingGlobalSave = true;
        g_globalSaveFailed = true;
        g_lastGlobalDirtyTime = SteadyClock::now();
        PaperLogger.error("SaveGlobalConfigOnly: failed writing config.json; retry backed off");
    }
    return ok;
}

bool SaveTweakConfig() {
    if (!g_globalConfigTrusted || !g_activeSlotTrusted) {
        g_pendingSlotSave = false;
        g_slotSaveFailed = false;
        PaperLogger.warn("SaveTweakConfig: skipped (globalTrusted={}, slotTrusted={}) to protect disk files",
                         g_globalConfigTrusted, g_activeSlotTrusted);
        return false;
    }
    bool globalOk = SaveGlobalConfigOnly();
    bool slotOk = WriteSlotFile(g_config.activeSlot);
    if (slotOk) {
        g_pendingSlotSave = false;
        g_slotSaveFailed = false;
    } else {
        g_pendingSlotSave = true;
        g_slotSaveFailed = true;
        g_lastSlotDirtyTime = SteadyClock::now();
        PaperLogger.error("SaveTweakConfig: failed writing slot {} file; retry backed off", g_config.activeSlot);
    }
    return globalOk && slotOk;
}

void ScheduleDebouncedSave() {
    if (!g_globalConfigTrusted || !g_activeSlotTrusted) {
        g_pendingSlotSave = false;
        return;
    }
    g_pendingSlotSave = true;
    // Do NOT clear g_slotSaveFailed here — failure state clears only after a confirmed disk write.
    g_lastSlotDirtyTime = SteadyClock::now();
}

void FlushPendingGlobalSave(bool force) {
    if (!g_pendingGlobalSave) return;
    if (!g_globalConfigTrusted) {
        g_pendingGlobalSave = false;
        g_globalSaveFailed = false;
        return;
    }
    if (!force) {
        float const waitSec = g_globalSaveFailed ? kSaveRetryBackoffSec : kSaveDebounceSec;
        float elapsed = std::chrono::duration<float>(SteadyClock::now() - g_lastGlobalDirtyTime).count();
        if (elapsed < waitSec) return;
    }
    SaveGlobalConfigOnly();
}

void FlushPendingConfigSave(bool force) {
    FlushPendingGlobalSave(force);

    if (!g_pendingSlotSave) return;
    if (!g_globalConfigTrusted || !g_activeSlotTrusted) {
        g_pendingSlotSave = false;
        g_slotSaveFailed = false;
        return;
    }
    if (!force) {
        float const waitSec = g_slotSaveFailed ? kSaveRetryBackoffSec : kSaveDebounceSec;
        float elapsed = std::chrono::duration<float>(SteadyClock::now() - g_lastSlotDirtyTime).count();
        if (elapsed < waitSec) return;
    }
    bool slotOk = WriteSlotFile(g_config.activeSlot);
    if (slotOk) {
        g_pendingSlotSave = false;
        g_slotSaveFailed = false;
    } else {
        g_pendingSlotSave = true;
        g_slotSaveFailed = true;
        g_lastSlotDirtyTime = SteadyClock::now();
        PaperLogger.error("FlushPendingConfigSave: failed writing slot {}; retry backed off", g_config.activeSlot);
    }
}

bool SwitchToSlot(int slot) {
    if (SceneTracker::IsInGameplay()) {
        PaperLogger.warn("SwitchToSlot: refused during gameplay/transition (requested slot {})", slot);
        return false;
    }
    if (slot < 1 || slot > kSlotCount) {
        PaperLogger.warn("SwitchToSlot: invalid slot {}", slot);
        return false;
    }
    if (!g_globalConfigTrusted) {
        PaperLogger.error("SwitchToSlot: refused while global config is untrusted (startup read failed)");
        return false;
    }
    if (slot == g_config.activeSlot && g_activeSlotTrusted) return true;

    // Cancel any active menu gesture grab BEFORE mutating slots so an in-flight
    // grab anchor/storedConfig from the old slot can never overwrite the new slot.
    GestureController::CancelActiveGrab("slot switch");

    if (g_activeSlotTrusted) {
        FlushPendingConfigSave(/*force=*/true);

        // Persist current in-memory offsets atomically to the OLD slot before swapping.
        // Abort slot switch if saving the old slot fails so uncommitted edits are never lost.
        if (!WriteSlotFile(g_config.activeSlot)) {
            PaperLogger.error("SwitchToSlot: failed to persist old slot {}; aborting switch to slot {}",
                              g_config.activeSlot, slot);
            g_pendingSlotSave = true;
            g_slotSaveFailed = true;
            g_lastSlotDirtyTime = SteadyClock::now();
            return false;
        }
    } else if (g_legacyMigrationPending) {
        // Unmigrated legacy left/right offsets from config.json belong to g_config.activeSlot.
        // Complete or resolve that migration before changing activeSlot so legacy offsets are never orphaned.
        HandTweakConfig tmpL{}, tmpR{};
        auto curRes = ReadSlotFileInto(g_config.activeSlot, tmpL, tmpR);
        if (curRes == JsonReadResult::Missing) {
            if (!WriteSlotFileFrom(g_config.activeSlot, g_legacyLeft, g_legacyRight)) {
                PaperLogger.error("SwitchToSlot: failed migrating legacy offsets into slot {}; aborting switch",
                                  g_config.activeSlot);
                return false;
            }
            g_legacyMigrationPending = false;
        } else if (curRes == JsonReadResult::Loaded) {
            g_legacyMigrationPending = false;
        } else {
            PaperLogger.error("SwitchToSlot: current slot {} unreadable while legacy migration pending; aborting switch",
                              g_config.activeSlot);
            return false;
        }
    } else {
        // Active slot failed to load on cold boot: NEVER overwrite its file on disk with
        // fallback in-memory values when switching away!
        PaperLogger.warn("SwitchToSlot: skipping save of untrusted old slot {} to protect its file on disk",
                         g_config.activeSlot);
        g_pendingSlotSave = false;
        g_slotSaveFailed = false;
    }

    // Read the target slot into temporary structs BEFORE mutating activeSlot or in-memory
    // offsets, and NEVER overwrite an existing target slot file on read/parse/validation error!
    HandTweakConfig nextLeft{};
    HandTweakConfig nextRight{};
    auto readRes = ReadSlotFileInto(slot, nextLeft, nextRight);
    if (readRes == JsonReadResult::Error) {
        PaperLogger.error("SwitchToSlot: failed reading/validating existing target slot {}; aborting switch", slot);
        return false;
    }
    if (readRes == JsonReadResult::Missing) {
        if (!WriteSlotFileFrom(slot, nextLeft, nextRight)) {
            PaperLogger.error("SwitchToSlot: failed initializing missing target slot {}; aborting switch", slot);
            return false;
        }
    }

    // Persist activeSlot to config.json atomically BEFORE committing the in-memory switch so
    // disk activeSlot and in-memory activeSlot never silently diverge on I/O failure.
    if (!WriteGlobalConfigDocument(slot, g_legacyMigrationPending)) {
        PaperLogger.error("SwitchToSlot: failed persisting activeSlot={} to global config; aborting switch", slot);
        return false;
    }

    int const oldSlot = g_config.activeSlot;
    g_config.activeSlot = slot;
    g_config.left = nextLeft;
    g_config.right = nextRight;
    g_activeSlotTrusted = true;

    SyncEulerFromQuat(g_config.left);
    SyncEulerFromQuat(g_config.right);

    g_pendingSlotSave = false;
    g_slotSaveFailed = false;
    g_pendingGlobalSave = false;
    g_globalSaveFailed = false;
    GameplayCalibrator::NotifyOffsetsChanged();

    PaperLogger.info("Switched slot {} → {}", oldSlot, slot);
    return true;
}

void SyncQuatFromEuler(HandTweakConfig& cfg) {
    cfg.rotation = UnityEngine::Quaternion::Euler(cfg.rotationEuler);
}

void SyncEulerFromQuat(HandTweakConfig& cfg) {
    auto e = cfg.rotation.get_eulerAngles();
    auto clamp = [](float a) { return a > 180.0f ? a - 360.0f : a; };
    cfg.rotationEuler = {clamp(e.x), clamp(e.y), clamp(e.z)};
}
