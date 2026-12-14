#include "native_offset_sync.hpp"

#include "config.hpp"
#include "gameplay_calibrator.hpp"
#include "gesture_controller.hpp"
#include "main.hpp"
#include "offset_controller.hpp"
#include "scene_tracker.hpp"

#include "BeatSaber/GameSettings/Controller.hpp"
#include "BeatSaber/GameSettings/ControllerProfile.hpp"
#include "BeatSaber/GameSettings/ControllerProfileFileModel.hpp"
#include "BeatSaber/GameSettings/ControllerProfilesModel.hpp"
#include "BeatSaber/GameSettings/ControllerProfilesSettingsViewController.hpp"
#include "GlobalNamespace/IVRPlatformHelper.hpp"
#include "GlobalNamespace/SettingsFlowCoordinator.hpp"
#include "GlobalNamespace/SettingsIO.hpp"
#include "GlobalNamespace/SettingsManager.hpp"
#include "GlobalNamespace/VRController.hpp"
#include "GlobalNamespace/VRControllerTransformOffset.hpp"
#include "GlobalNamespace/VRControllersValueSettingsOffsets.hpp"
#include "System/AggregateException.hpp"
#include "System/Collections/Generic/List_1.hpp"
#include "System/Threading/Tasks/Task.hpp"
#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Pose.hpp"
#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Resources.hpp"
#include "UnityEngine/Vector3.hpp"
#include "UnityEngine/XR/XRNode.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <list>
#include <string>
#include <unordered_set>
#include <vector>

namespace {

constexpr float kNativeSliderMaxM = 0.10f;    // Beat Saber native UI slider range (+-10 cm)
constexpr int kExpectedMinProfiles = 6;       // Built-in Default (1+) + 5 Custom modifiable profiles
constexpr int kExpectedCustomProfiles = 5;
constexpr float kRoundTripPosTolM = 5e-4f;    // 0.5 mm export round-trip verification tolerance
constexpr double kRoundTripRotTolDeg = 0.10;  // 0.1 deg export round-trip verification tolerance
// Tight float32 rounding tolerance (10 um = 0.01 mm) for exact-boundary DecomposePivotAndZ:
// ~300x larger than float32 ULP at 1m (~3e-8 m), while rejecting genuine >=0.05 mm out-of-range offsets.
constexpr double kDecomposeFloatDriftTolM = 1e-5;

enum class LoadOutcome { Unknown, InFlight, Succeeded, Failed };

struct ModelTaskEntry {
    BeatSaber::GameSettings::ControllerProfilesModel* model{nullptr};
    std::list<SafePtr<System::Threading::Tasks::Task>> activeLoadTasks{};
    LoadOutcome lastLoadOutcome{LoadOutcome::Unknown};
    std::list<SafePtr<System::Threading::Tasks::Task>> activeSaveTasks{};
};

std::list<ModelTaskEntry> g_modelTasks{};
std::chrono::steady_clock::time_point g_lastModelTaskReapTime{};
// Tracks models whose selectedProfile switched in-memory (Default -> Custom 1) and whose
// SettingsIO::SaveAsync has not yet been confirmed successful on disk, so retries never skip SettingsIO.
std::unordered_set<BeatSaber::GameSettings::ControllerProfilesModel*> g_modelsNeedingSettingsSave{};

struct PendingExportState {
    bool active{false};
    BeatSaber::GameSettings::ControllerProfilesModel* model{nullptr};
    SafePtr<System::Threading::Tasks::Task> profilesTask{};
    SafePtr<System::Threading::Tasks::Task> settingsTask{};
    bool needSettingsSave{false};
    bool settingsStartFailed{false};
    bool loggedPollQueryErr{false};
    int profileNumber{0};
    bool switchedFromDefault{false};
    bool posOverNativeSlider{false};
    int slot{0};
};

PendingExportState g_pendingExport{};

template <typename T>
bool RawUnityAlive(T* obj) {
    return obj != nullptr && UnityEngine::Object::op_Implicit_bool(obj);
}

bool IsFiniteVec3(UnityEngine::Vector3 const& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool TryNormalizeQuat(UnityEngine::Quaternion const& q, UnityEngine::Quaternion& out) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) ||
        !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    double n2 = static_cast<double>(q.x) * q.x +
                static_cast<double>(q.y) * q.y +
                static_cast<double>(q.z) * q.z +
                static_cast<double>(q.w) * q.w;
    if (!std::isfinite(n2) || n2 < 1e-6) {
        return false;
    }
    double inv = 1.0 / std::sqrt(n2);
    out = {
        static_cast<float>(q.x * inv),
        static_cast<float>(q.y * inv),
        static_cast<float>(q.z * inv),
        static_cast<float>(q.w * inv),
    };
    return std::isfinite(out.x) && std::isfinite(out.y) &&
           std::isfinite(out.z) && std::isfinite(out.w);
}

bool TryWrapDeg180(float deg, float& out) {
    if (!std::isfinite(deg)) return false;
    double d = std::fmod(static_cast<double>(deg), 360.0);
    if (d > 180.0) d -= 360.0;
    if (d <= -180.0) d += 360.0;
    if (!std::isfinite(d)) return false;
    out = static_cast<float>(d);
    return std::isfinite(out);
}

UnityEngine::Quaternion ConjQuat(UnityEngine::Quaternion const& q) {
    return {-q.x, -q.y, -q.z, q.w};
}

UnityEngine::Quaternion MulQuat(UnityEngine::Quaternion const& a, UnityEngine::Quaternion const& b) {
    return UnityEngine::Quaternion::op_Multiply(a, b);
}

UnityEngine::Vector3 RotVec(UnityEngine::Quaternion const& q, UnityEngine::Vector3 const& v) {
    return UnityEngine::Quaternion::op_Multiply(q, v);
}

UnityEngine::Vector3 MirrorVec(UnityEngine::Vector3 const& v) {
    return {-v.x, v.y, v.z};
}

UnityEngine::Quaternion MirrorQuat(UnityEngine::Quaternion const& q) {
    return {q.x, -q.y, -q.z, q.w};
}

bool TryQuatToEuler180(UnityEngine::Quaternion const& q, UnityEngine::Vector3& out) {
    UnityEngine::Quaternion qn{};
    if (!TryNormalizeQuat(q, qn)) return false;
    auto e = qn.get_eulerAngles();
    float ex = 0.0f, ey = 0.0f, ez = 0.0f;
    if (!TryWrapDeg180(e.x, ex) || !TryWrapDeg180(e.y, ey) || !TryWrapDeg180(e.z, ez)) {
        return false;
    }
    out = {ex, ey, ez};
    return true;
}

float Vec3Dist(UnityEngine::Vector3 const& a, UnityEngine::Vector3 const& b) {
    double dx = static_cast<double>(a.x) - b.x;
    double dy = static_cast<double>(a.y) - b.y;
    double dz = static_cast<double>(a.z) - b.z;
    return static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz));
}

// Numerically stable double-precision quaternion angular distance via relative quaternion atan2
// (eliminates float32 norm drift and acos near-1 error amplification at small angles).
double QuatAngleDeg(UnityEngine::Quaternion const& a, UnityEngine::Quaternion const& b) {
    double na = std::sqrt(static_cast<double>(a.x) * a.x + static_cast<double>(a.y) * a.y +
                          static_cast<double>(a.z) * a.z + static_cast<double>(a.w) * a.w);
    double nb = std::sqrt(static_cast<double>(b.x) * b.x + static_cast<double>(b.y) * b.y +
                          static_cast<double>(b.z) * b.z + static_cast<double>(b.w) * b.w);
    if (!std::isfinite(na) || !std::isfinite(nb) || na < 1e-12 || nb < 1e-12) {
        return 180.0;
    }
    double ax = a.x / na, ay = a.y / na, az = a.z / na, aw = a.w / na;
    double bx = b.x / nb, by = b.y / nb, bz = b.z / nb, bw = b.w / nb;
    // q_rel = a^-1 * b
    double rx = aw * bx - ax * bw - ay * bz + az * by;
    double ry = aw * by + ax * bz - ay * bw - az * bx;
    double rz = aw * bz - ax * by + ay * bx - az * bw;
    double rw = aw * bw + ax * bx + ay * by + az * bz;
    double vNorm = std::sqrt(rx * rx + ry * ry + rz * rz);
    return 2.0 * std::atan2(vNorm, std::fabs(rw)) * (180.0 / 3.14159265358979323846);
}

// Formally observe a completed Task's terminal state. When Faulted, calls Task::get_Exception()
// so .NET's TaskExceptionHolder::MarkAsHandled() marks the exception observed and logs details.
void ObserveCompletedTask(System::Threading::Tasks::Task* t, char const* label,
                          bool& outFaulted, bool& outCanceled) {
    outFaulted = false;
    outCanceled = false;
    if (t == nullptr) {
        outFaulted = true;
        return;
    }
    try {
        outFaulted = t->get_IsFaulted();
        outCanceled = t->get_IsCanceled();
        if (outFaulted) {
            auto* aggEx = t->get_Exception();
            std::string exDesc = "<no exception object>";
            if (aggEx != nullptr) {
                try {
                    auto* flat = aggEx->Flatten();
                    StringW s = (flat != nullptr) ? flat->ToString() : aggEx->ToString();
                    if (s) exDesc = static_cast<std::string>(s);
                } catch (...) {
                    exDesc = "<exception formatting failed>";
                }
            }
            PaperLogger.error("NativeOffsetSync: {} FAULTED: {}", label, exDesc);
        } else if (outCanceled) {
            PaperLogger.warn("NativeOffsetSync: {} CANCELED", label);
        }
    } catch (...) {
        outFaulted = true;
        PaperLogger.error("NativeOffsetSync: exception while inspecting completed {}", label);
    }
}

ModelTaskEntry* FindModelTaskEntry(BeatSaber::GameSettings::ControllerProfilesModel* model) {
    for (auto& e : g_modelTasks) {
        if (e.model == model) return &e;
    }
    return nullptr;
}

ModelTaskEntry& GetOrCreateModelTaskEntry(BeatSaber::GameSettings::ControllerProfilesModel* model) {
    if (auto* existing = FindModelTaskEntry(model)) {
        return *existing;
    }
    // Keep table bounded by evicting completed idle entries first if needed.
    if (g_modelTasks.size() >= 16) {
        for (auto it = g_modelTasks.begin(); it != g_modelTasks.end(); ++it) {
            if (it->activeLoadTasks.empty() && it->activeSaveTasks.empty()) {
                g_modelTasks.erase(it);
                break;
            }
        }
    }
    auto& entry = g_modelTasks.emplace_back();
    entry.model = model;
    entry.lastLoadOutcome = LoadOutcome::Unknown;
    return entry;
}

// Reap all completed load/save tasks for a model entry (supporting multiple overlapping tasks
// without overwriting earlier in-flight tasks) and release completed GC roots immediately.
// Returns true ONLY when no load/save task is pending AND all status queries succeeded reliably.
// Never clears g_modelsNeedingSettingsSave on LoadAsync (Settings persistence is independent of Profile load).
bool ReapModelTasksAndCheckIdle(ModelTaskEntry& e, bool& outLoadFailed) {
    outLoadFailed = false;
    bool busy = false;

    for (auto it = e.activeLoadTasks.begin(); it != e.activeLoadTasks.end();) {
        if (!*it) {
            it = e.activeLoadTasks.erase(it);
            continue;
        }
        try {
            auto* t = it->ptr();
            if (t->get_IsCompleted()) {
                bool faulted = false, canceled = false;
                ObserveCompletedTask(t, "ControllerProfilesModel::LoadAsync", faulted, canceled);
                e.lastLoadOutcome = (faulted || canceled) ? LoadOutcome::Failed : LoadOutcome::Succeeded;
                it = e.activeLoadTasks.erase(it);
                continue;
            }
            e.lastLoadOutcome = LoadOutcome::InFlight;
            busy = true;
        } catch (...) {
            // Cannot reliably inspect task status — treat as busy and retain GC root.
            busy = true;
        }
        ++it;
    }

    for (auto it = e.activeSaveTasks.begin(); it != e.activeSaveTasks.end();) {
        if (!*it) {
            it = e.activeSaveTasks.erase(it);
            continue;
        }
        try {
            auto* t = it->ptr();
            if (t->get_IsCompleted()) {
                // Avoid double-observing our own pending export task while PollPendingExport owns it.
                bool const isOwnedByPendingExport =
                    g_pendingExport.active && g_pendingExport.profilesTask &&
                    g_pendingExport.profilesTask.ptr() == t;
                if (!isOwnedByPendingExport) {
                    bool faulted = false, canceled = false;
                    ObserveCompletedTask(t, "ControllerProfilesModel::SaveAsync(external)", faulted, canceled);
                    it = e.activeSaveTasks.erase(it);
                    continue;
                }
                busy = true;
            } else {
                busy = true;
            }
        } catch (...) {
            busy = true;
        }
        ++it;
    }

    if (!e.activeLoadTasks.empty()) {
        e.lastLoadOutcome = LoadOutcome::InFlight;
        busy = true;
    }
    outLoadFailed = (e.lastLoadOutcome == LoadOutcome::Failed);
    return !busy;
}

void ReapAllModelTasksPeriodically() {
    if (g_modelTasks.empty()) return;
    auto const now = std::chrono::steady_clock::now();
    float const elapsed = std::chrono::duration<float>(now - g_lastModelTaskReapTime).count();
    if (elapsed >= 0.0f && elapsed < 0.50f) return;
    g_lastModelTaskReapTime = now;

    for (auto it = g_modelTasks.begin(); it != g_modelTasks.end();) {
        bool loadFailed = false;
        bool idle = ReapModelTasksAndCheckIdle(*it, loadFailed);
        if (idle && !loadFailed && it->activeLoadTasks.empty() && it->activeSaveTasks.empty()) {
            it = g_modelTasks.erase(it);
        } else {
            ++it;
        }
    }
}

void RecordNativeLoadTask(BeatSaber::GameSettings::ControllerProfilesModel* self,
                          System::Threading::Tasks::Task* task) {
    if (self == nullptr) return;
    auto& e = GetOrCreateModelTaskEntry(self);
    if (task != nullptr) {
        e.activeLoadTasks.emplace_back(task);
        e.lastLoadOutcome = LoadOutcome::InFlight;
        bool loadFailed = false;
        (void)ReapModelTasksAndCheckIdle(e, loadFailed);
    } else {
        e.lastLoadOutcome = LoadOutcome::Failed;
    }
}

void RecordNativeSaveTask(BeatSaber::GameSettings::ControllerProfilesModel* self,
                          System::Threading::Tasks::Task* task) {
    if (self == nullptr) return;
    auto& e = GetOrCreateModelTaskEntry(self);
    if (task != nullptr) {
        e.activeSaveTasks.emplace_back(task);
        bool loadFailed = false;
        (void)ReapModelTasksAndCheckIdle(e, loadFailed);
    }
}

bool IsNativeSettingsActive() {
    try {
        auto fcArr = UnityEngine::Resources::FindObjectsOfTypeAll<
            GlobalNamespace::SettingsFlowCoordinator*>();
        if (fcArr) {
            for (auto* fc : fcArr) {
                if (RawUnityAlive(fc) && fc->get_isActivated()) {
                    return true;
                }
            }
        }
        auto vcArr = UnityEngine::Resources::FindObjectsOfTypeAll<
            BeatSaber::GameSettings::ControllerProfilesSettingsViewController*>();
        if (vcArr) {
            for (auto* vc : vcArr) {
                if (RawUnityAlive(vc) && vc->get_isActivated()) {
                    return true;
                }
            }
        }
    } catch (...) {
        // Fail-safe: if querying settings UI throws, refuse sync rather than risking a race.
        return true;
    }
    return false;
}

struct NativeContext {
    BeatSaber::GameSettings::ControllerProfilesModel* model{nullptr};
    GlobalNamespace::SettingsManager* settingsManager{nullptr};
    GlobalNamespace::IVRPlatformHelper* vrHelper{nullptr};
};

// Resolve the unique authoritative ControllerProfilesModel bound to active VRControllers first,
// refusing ambiguous multi-model states rather than guessing by Resources enumeration order.
NativeOffsetSync::SyncError ResolveNativeContext(NativeContext& ctx, bool forWrite) {
    ctx = {};

    if (IsNativeSettingsActive()) {
        PaperLogger.warn("NativeOffsetSync: refused while native Settings UI is open");
        return NativeOffsetSync::SyncError::SettingsOpen;
    }

    auto collectUnique = [](std::vector<BeatSaber::GameSettings::ControllerProfilesModel*>& list,
                            BeatSaber::GameSettings::ControllerProfilesModel* m) {
        if (m == nullptr) return;
        if (std::find(list.begin(), list.end(), m) == list.end()) {
            list.push_back(m);
        }
    };

    // Priority 1: models actively referenced by live VRController -> VRControllersValueSettingsOffsets.
    std::vector<BeatSaber::GameSettings::ControllerProfilesModel*> activeModels;
    auto ctrlArr = UnityEngine::Resources::FindObjectsOfTypeAll<GlobalNamespace::VRController*>();
    if (ctrlArr) {
        for (auto* vc : ctrlArr) {
            if (!RawUnityAlive(vc) || !vc->get_isActiveAndEnabled()) continue;
            auto go = vc->get_gameObject();
            if (!RawUnityAlive(go.ptr()) || !go->get_activeInHierarchy()) continue;
            if (!vc->_transformOffset || !RawUnityAlive(vc->_transformOffset.ptr())) continue;
            auto valOffsets = vc->_transformOffset.try_cast<GlobalNamespace::VRControllersValueSettingsOffsets>();
            if (valOffsets.has_value() && RawUnityAlive(valOffsets.value().ptr())) {
                collectUnique(activeModels, valOffsets.value()->_controllersProfile);
            }
        }
    }

    if (activeModels.size() > 1) {
        PaperLogger.error("NativeOffsetSync: ambiguous multiple active ControllerProfilesModel instances ({})",
                          activeModels.size());
        return NativeOffsetSync::SyncError::ModelNotReady;
    }

    if (activeModels.size() == 1) {
        ctx.model = activeModels[0];
    } else {
        // Priority 2 fallback (only when no active VRController offsets are bound yet):
        // still require uniqueness across all live references.
        std::vector<BeatSaber::GameSettings::ControllerProfilesModel*> fallbackModels;
        auto offsetsArr = UnityEngine::Resources::FindObjectsOfTypeAll<
            GlobalNamespace::VRControllersValueSettingsOffsets*>();
        if (offsetsArr) {
            for (auto* off : offsetsArr) {
                if (!RawUnityAlive(off)) continue;
                collectUnique(fallbackModels, off->_controllersProfile);
            }
        }
        auto vcArr = UnityEngine::Resources::FindObjectsOfTypeAll<
            BeatSaber::GameSettings::ControllerProfilesSettingsViewController*>();
        if (vcArr) {
            for (auto* vc : vcArr) {
                if (!RawUnityAlive(vc)) continue;
                collectUnique(fallbackModels, vc->_profileModel);
            }
        }
        if (fallbackModels.size() != 1) {
            PaperLogger.error("NativeOffsetSync: expected 1 ControllerProfilesModel, found {}",
                              fallbackModels.size());
            return NativeOffsetSync::SyncError::ModelNotReady;
        }
        ctx.model = fallbackModels[0];
    }

    // Check per-model LoadAsync/SaveAsync task state bound specifically to ctx.model.
    if (auto* entry = FindModelTaskEntry(ctx.model)) {
        bool loadFailed = false;
        if (!ReapModelTasksAndCheckIdle(*entry, loadFailed)) {
            PaperLogger.warn("NativeOffsetSync: target model LoadAsync/SaveAsync still in flight");
            return NativeOffsetSync::SyncError::Busy;
        }
        if (loadFailed) {
            PaperLogger.error("NativeOffsetSync: target model LoadAsync previously faulted/canceled");
            return NativeOffsetSync::SyncError::ModelNotReady;
        }
    }

    // Use ctx.model's OWN references directly because UpdateSelectedProfile() and SaveAsync()
    // dereference ctx.model's own fields.
    ctx.settingsManager = ctx.model->_settingsManager;
    ctx.vrHelper = ctx.model->_vrPlatformHelper;

    if (!forWrite && ctx.vrHelper == nullptr && ctrlArr) {
        for (auto* vc : ctrlArr) {
            if (!RawUnityAlive(vc)) continue;
            if (vc->_vrPlatformHelper != nullptr) {
                ctx.vrHelper = vc->_vrPlatformHelper;
                break;
            }
        }
    }

    if (ctx.vrHelper == nullptr) {
        PaperLogger.error("NativeOffsetSync: IVRPlatformHelper is null");
        return NativeOffsetSync::SyncError::ModelNotReady;
    }

    if (forWrite) {
        if (ctx.model->_vrPlatformHelper == nullptr ||
            ctx.model->_settingsManager == nullptr ||
            ctx.model->_fileModel == nullptr ||
            ctx.model->_fileModel->_fileStorage == nullptr) {
            PaperLogger.error(
                "NativeOffsetSync: write prerequisites missing (vrHelper={}, settingsMgr={}, fileModel={}, fileStorage={})",
                ctx.model->_vrPlatformHelper != nullptr,
                ctx.model->_settingsManager != nullptr,
                ctx.model->_fileModel != nullptr,
                ctx.model->_fileModel != nullptr && ctx.model->_fileModel->_fileStorage != nullptr);
            return NativeOffsetSync::SyncError::ModelNotReady;
        }
    }

    // Verify ControllerProfilesModel::LoadAsync has populated all built-in + 5 custom profiles
    // and that every list entry is non-null (SaveAsync iterates the entire _profiles list).
    auto* profiles = ctx.model->_profiles;
    if (profiles == nullptr) {
        PaperLogger.error("NativeOffsetSync: ControllerProfilesModel._profiles is null");
        return NativeOffsetSync::SyncError::ModelNotReady;
    }
    int const count = profiles->get_Count();
    if (count < kExpectedMinProfiles) {
        PaperLogger.error("NativeOffsetSync: ControllerProfilesModel not fully loaded yet (count={})", count);
        return NativeOffsetSync::SyncError::ModelNotReady;
    }

    int modifiableCount = 0;
    for (int i = 0; i < count; ++i) {
        auto* p = profiles->get_Item(i);
        if (p == nullptr) {
            PaperLogger.error("NativeOffsetSync: _profiles[{}] is null (would throw in SaveAsync)", i);
            return NativeOffsetSync::SyncError::ModelNotReady;
        }
        if (p->modifiable) {
            ++modifiableCount;
        }
    }
    if (modifiableCount < kExpectedCustomProfiles) {
        PaperLogger.error("NativeOffsetSync: insufficient modifiable custom profiles ({}/{})",
                          modifiableCount, kExpectedCustomProfiles);
        return NativeOffsetSync::SyncError::ModelNotReady;
    }

    int const selIdx = ctx.model->get_selectedProfileIndex();
    if (selIdx < 0 || selIdx >= count || profiles->get_Item(selIdx) == nullptr) {
        PaperLogger.error("NativeOffsetSync: invalid selectedProfileIndex {} (count={})", selIdx, count);
        return NativeOffsetSync::SyncError::ModelNotReady;
    }

    return NativeOffsetSync::SyncError::None;
}

// Reproduces Beat Saber 1.40.8 VRController::TryGetControllerOffset (libil2cpp 0x39d1c20)
// directly from explicit (altHandling, customPos, customRot), bypassing our native-offset hooks.
bool ComputeNativeAnchorPose(GlobalNamespace::IVRPlatformHelper* vrHelper,
                             UnityEngine::XR::XRNode node,
                             bool altHandling,
                             UnityEngine::Vector3 customPos,
                             UnityEngine::Vector3 customRot,
                             UnityEngine::Pose& outPose) {
    if (vrHelper == nullptr) return false;
    if (!IsFiniteVec3(customPos) || !IsFiniteVec3(customRot)) return false;

    if (!altHandling) {
        UnityEngine::Pose pose{};
        if (!vrHelper->TryGetPoseOffsetForNode(node, byref(pose))) {
            return false;
        }
        UnityEngine::Quaternion qCheck{};
        if (!IsFiniteVec3(pose.position) || !TryNormalizeQuat(pose.rotation, qCheck)) {
            return false;
        }
        UnityEngine::XR::XRNode nodeRef = node;
        UnityEngine::Vector3 posRef = customPos;
        UnityEngine::Vector3 rotRef = customRot;
        GlobalNamespace::VRController::UpdatePoseOffset(
            byref(nodeRef), byref(posRef), byref(rotRef), byref(pose));
        if (!IsFiniteVec3(pose.position) || !TryNormalizeQuat(pose.rotation, pose.rotation)) {
            return false;
        }
        outPose = pose;
        return true;
    }

    // alternativeHandling == true ("Rotate then Move")
    UnityEngine::Pose rootPose = vrHelper->GetRootPositionOffsetForLegacyNodePose(node);
    UnityEngine::Quaternion qRootCheck{};
    if (!IsFiniteVec3(rootPose.position) || !TryNormalizeQuat(rootPose.rotation, qRootCheck)) {
        return false;
    }
    if (node == UnityEngine::XR::XRNode::LeftHand) {
        rootPose = GlobalNamespace::VRController::InvertControllerPose(rootPose);
    }
    UnityEngine::Vector3 legacyPos{0.0f, 0.0f, 0.0f};
    UnityEngine::Vector3 legacyRot{0.0f, 0.0f, 0.0f};
    if (!vrHelper->TryGetLegacyPoseOffsetForNode(node, byref(legacyPos), byref(legacyRot))) {
        return false;
    }
    if (!IsFiniteVec3(legacyPos) || !IsFiniteVec3(legacyRot)) {
        return false;
    }
    UnityEngine::Vector3 totalPos{
        legacyPos.x + customPos.x,
        legacyPos.y + customPos.y,
        legacyPos.z + customPos.z,
    };
    UnityEngine::Vector3 totalRot{
        legacyRot.x + customRot.x,
        legacyRot.y + customRot.y,
        legacyRot.z + customRot.z,
    };
    if (!IsFiniteVec3(totalPos) || !IsFiniteVec3(totalRot)) {
        return false;
    }
    if (node == UnityEngine::XR::XRNode::LeftHand) {
        totalPos.x = -totalPos.x;
        totalRot.y = -totalRot.y;
        totalRot.z = -totalRot.z;
    }
    UnityEngine::Pose rotAdj{{0.0f, 0.0f, 0.0f}, UnityEngine::Quaternion::Euler(totalRot)};
    UnityEngine::Pose p1 = GlobalNamespace::VRController::AdjustPose(rootPose, rotAdj);
    UnityEngine::Pose posAdj{totalPos, {0.0f, 0.0f, 0.0f, 1.0f}};
    UnityEngine::Pose result = GlobalNamespace::VRController::AdjustPose(p1, posAdj);
    if (!IsFiniteVec3(result.position) || !TryNormalizeQuat(result.rotation, result.rotation)) {
        return false;
    }
    outPose = result;
    return true;
}

// Decompose tCxj = pivot + d * zOffset subject to pivot in [-L, L]^3 and zOffset in [-L, L]
// (L = kMaxOffsetMeters = 0.50m).
// 1. If the exact feasible interval [zLo, zHi] is non-empty, picks minimum |z| inside it.
// 2. Otherwise minimizes exact clamped reconstruction residual E(z) over [-L, L] (piecewise-quadratic
//    over <=8 breakpoints, breaking ties by minimum |z|), and accepts ONLY if float32 residual is
//    within kDecomposeFloatDriftTolM (0.01 mm) — recovering exact corner points with 0 float32 bias
//    while rejecting genuine out-of-range offsets without silent truncation.
bool DecomposePivotAndZ(UnityEngine::Vector3 const& tCxj,
                        UnityEngine::Quaternion const& qCxj,
                        UnityEngine::Vector3& outPivot,
                        float& outZ) {
    UnityEngine::Vector3 dVec = RotVec(qCxj, {kSaberFwdX, kSaberFwdY, kSaberFwdZ});
    if (!IsFiniteVec3(dVec)) return false;

    double const L = static_cast<double>(kMaxOffsetMeters);
    double const t[3] = {tCxj.x, tCxj.y, tCxj.z};
    double const d[3] = {dVec.x, dVec.y, dVec.z};

    // Step 1: exact feasible interval check on strict [-L, L].
    double zLo = -L;
    double zHi = +L;
    bool exactFeasible = true;
    for (int i = 0; i < 3; ++i) {
        if (std::fabs(d[i]) < 1e-7) {
            if (std::fabs(t[i]) > L) {
                exactFeasible = false;
                break;
            }
            continue;
        }
        double a = (t[i] - L) / d[i];
        double b = (t[i] + L) / d[i];
        if (a > b) std::swap(a, b);
        zLo = std::max(zLo, a);
        zHi = std::min(zHi, b);
    }

    double bestZ = 0.0;
    if (exactFeasible && std::isfinite(zLo) && std::isfinite(zHi) && zLo <= zHi) {
        bestZ = std::clamp(0.0, zLo, zHi);
    } else {
        // Step 2: exact 1D piecewise-quadratic residual minimization on [-L, L].
        std::array<double, 8> pts{};
        int nPts = 0;
        pts[nPts++] = -L;
        pts[nPts++] = +L;
        for (int i = 0; i < 3; ++i) {
            if (std::fabs(d[i]) >= 1e-7) {
                double z1 = (t[i] - L) / d[i];
                double z2 = (t[i] + L) / d[i];
                if (z1 > -L && z1 < L) pts[nPts++] = z1;
                if (z2 > -L && z2 < L) pts[nPts++] = z2;
            }
        }
        std::sort(pts.begin(), pts.begin() + nPts);

        double bestErr = 1e30;
        double bestAbsZ = 1e30;
        auto consider = [&](double zCand) {
            double zc = std::clamp(zCand, -L, L);
            double err2 = 0.0;
            for (int i = 0; i < 3; ++i) {
                double v = t[i] - d[i] * zc;
                double clamped = std::clamp(v, -L, L);
                double diff = v - clamped;
                err2 += diff * diff;
            }
            double err = std::sqrt(err2);
            double az = std::fabs(zc);
            if (err < bestErr - 1e-12 || (std::fabs(err - bestErr) <= 1e-12 && az < bestAbsZ)) {
                bestErr = err;
                bestAbsZ = az;
                bestZ = zc;
            }
        };

        for (int k = 0; k < nPts; ++k) {
            consider(pts[k]);
        }
        for (int k = 0; k + 1 < nPts; ++k) {
            double u = pts[k], v = pts[k + 1];
            if (v - u <= 1e-12) continue;
            double mid = 0.5 * (u + v);
            double num = 0.0, den = 0.0;
            for (int i = 0; i < 3; ++i) {
                double val = t[i] - d[i] * mid;
                if (val > L) {
                    num += d[i] * (t[i] - L);
                    den += d[i] * d[i];
                } else if (val < -L) {
                    num += d[i] * (t[i] + L);
                    den += d[i] * d[i];
                }
            }
            if (den > 1e-12) {
                consider(std::clamp(num / den, u, v));
            } else {
                // Flat optimal residual interval: explicitly evaluate the minimum-|z| point in [u, v].
                consider(std::clamp(0.0, u, v));
            }
        }

        if (!std::isfinite(bestErr) || bestErr > kDecomposeFloatDriftTolM) {
            return false;
        }
    }

    bestZ = std::clamp(bestZ, -L, L);
    double px = std::clamp(t[0] - d[0] * bestZ, -L, L);
    double py = std::clamp(t[1] - d[1] * bestZ, -L, L);
    double pz = std::clamp(t[2] - d[2] * bestZ, -L, L);

    outPivot = {static_cast<float>(px), static_cast<float>(py), static_cast<float>(pz)};
    outZ = static_cast<float>(bestZ);
    if (!IsOffsetWithinBounds(outPivot) || !IsScalarOffsetWithinBounds(outZ)) {
        return false;
    }

    // Final float32 round-trip verification against tCxj.
    UnityEngine::Vector3 checkOff = RotVec(qCxj, {kSaberFwdX * outZ, kSaberFwdY * outZ, kSaberFwdZ * outZ});
    UnityEngine::Vector3 tCheck{
        outPivot.x + checkOff.x,
        outPivot.y + checkOff.y,
        outPivot.z + checkOff.z,
    };
    return IsFiniteVec3(tCheck) && static_cast<double>(Vec3Dist(tCheck, tCxj)) <= kDecomposeFloatDriftTolM;
}

NativeOffsetSync::SyncError ImportSingleHand(GlobalNamespace::IVRPlatformHelper* vrHelper,
                                             UnityEngine::XR::XRNode node,
                                             bool altHandling,
                                             BeatSaber::GameSettings::Controller const& nativeCtrl,
                                             HandTweakConfig& outHand) {
    if (!IsFiniteVec3(nativeCtrl.position) || !IsFiniteVec3(nativeCtrl.rotation)) {
        return NativeOffsetSync::SyncError::InvalidMath;
    }

    UnityEngine::Vector3 const zero{0.0f, 0.0f, 0.0f};
    UnityEngine::Pose hwPose{};
    UnityEngine::Pose nativePose{};
    if (!ComputeNativeAnchorPose(vrHelper, node, altHandling, zero, zero, hwPose) ||
        !ComputeNativeAnchorPose(vrHelper, node, altHandling,
                                 nativeCtrl.position, nativeCtrl.rotation, nativePose)) {
        return NativeOffsetSync::SyncError::InvalidMath;
    }

    // Solve C * H = P_native  ==>  C = P_native * H^-1
    UnityEngine::Quaternion qH{}, qN{}, qCxj{};
    if (!TryNormalizeQuat(hwPose.rotation, qH) ||
        !TryNormalizeQuat(nativePose.rotation, qN) ||
        !TryNormalizeQuat(MulQuat(qN, ConjQuat(qH)), qCxj)) {
        return NativeOffsetSync::SyncError::InvalidMath;
    }

    auto rotPH = RotVec(qCxj, hwPose.position);
    UnityEngine::Vector3 tCxj{
        nativePose.position.x - rotPH.x,
        nativePose.position.y - rotPH.y,
        nativePose.position.z - rotPH.z,
    };
    if (!IsFiniteVec3(tCxj)) {
        return NativeOffsetSync::SyncError::InvalidMath;
    }

    UnityEngine::Vector3 pivot{};
    float zOffset = 0.0f;
    if (!DecomposePivotAndZ(tCxj, qCxj, pivot, zOffset)) {
        PaperLogger.warn(
            "ImportSingleHand: native pose requires tCxj=({:.3f},{:.3f},{:.3f})cm which exceeds CongXinJian +-50cm bounds",
            tCxj.x * 100.0f, tCxj.y * 100.0f, tCxj.z * 100.0f);
        return NativeOffsetSync::SyncError::OutOfRange;
    }

    UnityEngine::Vector3 euler{};
    if (!TryQuatToEuler180(qCxj, euler)) {
        return NativeOffsetSync::SyncError::InvalidMath;
    }

    outHand.pivot = pivot;
    outHand.zOffset = zOffset;
    outHand.rotation = qCxj;
    outHand.rotationEuler = euler;
    return NativeOffsetSync::SyncError::None;
}

bool ExportSingleHand(GlobalNamespace::IVRPlatformHelper* vrHelper,
                      UnityEngine::XR::XRNode node,
                      bool srcAltHandling,
                      bool dstAltHandling,
                      HandTweakConfig const& hand,
                      UnityEngine::Vector3& outPos,
                      UnityEngine::Vector3& outRot) {
    bool const isLeft = (node == UnityEngine::XR::XRNode::LeftHand);

    if (!IsOffsetWithinBounds(hand.pivot) || !IsScalarOffsetWithinBounds(hand.zOffset)) {
        return false;
    }
    UnityEngine::Quaternion qCxj{};
    if (!TryNormalizeQuat(hand.rotation, qCxj)) {
        return false;
    }

    // Match OffsetController::BuildCache exactly: tCxj = pivot + qCxj * (kSaberFwd * zOffset)
    UnityEngine::Vector3 bladeOff{
        kSaberFwdX * hand.zOffset,
        kSaberFwdY * hand.zOffset,
        kSaberFwdZ * hand.zOffset,
    };
    auto rotBlade = RotVec(qCxj, bladeOff);
    UnityEngine::Vector3 tCxj{
        hand.pivot.x + rotBlade.x,
        hand.pivot.y + rotBlade.y,
        hand.pivot.z + rotBlade.z,
    };
    if (!IsFiniteVec3(tCxj)) return false;

    UnityEngine::Vector3 const zero{0.0f, 0.0f, 0.0f};
    UnityEngine::Pose srcHwPose{};
    if (!ComputeNativeAnchorPose(vrHelper, node, srcAltHandling, zero, zero, srcHwPose)) {
        return false;
    }

    // Target final anchor pose from currently active pre-export mode: P_target = C * H_src
    UnityEngine::Quaternion qHSrc{};
    if (!TryNormalizeQuat(srcHwPose.rotation, qHSrc)) return false;
    auto rotPH = RotVec(qCxj, srcHwPose.position);
    UnityEngine::Vector3 pTgt{
        tCxj.x + rotPH.x,
        tCxj.y + rotPH.y,
        tCxj.z + rotPH.z,
    };
    UnityEngine::Quaternion qTgt{};
    if (!IsFiniteVec3(pTgt) || !TryNormalizeQuat(MulQuat(qCxj, qHSrc), qTgt)) {
        return false;
    }

    if (!dstAltHandling) {
        UnityEngine::Pose dstHwPose = srcHwPose;
        UnityEngine::Quaternion qHDst = qHSrc;
        if (dstAltHandling != srcAltHandling) {
            if (!ComputeNativeAnchorPose(vrHelper, node, false, zero, zero, dstHwPose) ||
                !TryNormalizeQuat(dstHwPose.rotation, qHDst)) {
                return false;
            }
        }
        // Standard mode: P_native = H_dst * A_eff  ==>  A_eff = H_dst^-1 * P_target
        UnityEngine::Vector3 dp{
            pTgt.x - dstHwPose.position.x,
            pTgt.y - dstHwPose.position.y,
            pTgt.z - dstHwPose.position.z,
        };
        auto qHInv = ConjQuat(qHDst);
        auto pEff = RotVec(qHInv, dp);
        UnityEngine::Quaternion qEff{};
        if (!IsFiniteVec3(pEff) || !TryNormalizeQuat(MulQuat(qHInv, qTgt), qEff)) {
            return false;
        }
        if (isLeft) {
            outPos = MirrorVec(pEff);
            if (!TryQuatToEuler180(MirrorQuat(qEff), outRot)) return false;
        } else {
            outPos = pEff;
            if (!TryQuatToEuler180(qEff, outRot)) return false;
        }
    } else {
        // alternativeHandling == true:
        // P_target = R_root * (0, qTotHand) * (pTotHand, I)
        UnityEngine::Pose rootPose = vrHelper->GetRootPositionOffsetForLegacyNodePose(node);
        UnityEngine::Quaternion qRootCheck{};
        if (!IsFiniteVec3(rootPose.position) || !TryNormalizeQuat(rootPose.rotation, qRootCheck)) {
            return false;
        }
        if (isLeft) {
            rootPose = GlobalNamespace::VRController::InvertControllerPose(rootPose);
        }
        UnityEngine::Vector3 legacyPos{0.0f, 0.0f, 0.0f};
        UnityEngine::Vector3 legacyRot{0.0f, 0.0f, 0.0f};
        if (!vrHelper->TryGetLegacyPoseOffsetForNode(node, byref(legacyPos), byref(legacyRot))) {
            return false;
        }
        if (!IsFiniteVec3(legacyPos) || !IsFiniteVec3(legacyRot)) {
            return false;
        }
        UnityEngine::Quaternion qRoot{}, qTotHand{};
        if (!TryNormalizeQuat(rootPose.rotation, qRoot) ||
            !TryNormalizeQuat(MulQuat(ConjQuat(qRoot), qTgt), qTotHand)) {
            return false;
        }
        UnityEngine::Vector3 dp{
            pTgt.x - rootPose.position.x,
            pTgt.y - rootPose.position.y,
            pTgt.z - rootPose.position.z,
        };
        auto pTotHand = RotVec(ConjQuat(qTgt), dp);
        if (!IsFiniteVec3(pTotHand)) return false;
        UnityEngine::Vector3 pTot = isLeft ? MirrorVec(pTotHand) : pTotHand;
        UnityEngine::Vector3 rTot{};
        if (!TryQuatToEuler180(isLeft ? MirrorQuat(qTotHand) : qTotHand, rTot)) {
            return false;
        }
        outPos = {
            pTot.x - legacyPos.x,
            pTot.y - legacyPos.y,
            pTot.z - legacyPos.z,
        };
        float rx = 0.0f, ry = 0.0f, rz = 0.0f;
        if (!TryWrapDeg180(rTot.x - legacyRot.x, rx) ||
            !TryWrapDeg180(rTot.y - legacyRot.y, ry) ||
            !TryWrapDeg180(rTot.z - legacyRot.z, rz)) {
            return false;
        }
        outRot = {rx, ry, rz};
    }

    if (!IsFiniteVec3(outPos) || !IsFiniteVec3(outRot)) {
        return false;
    }

    // Round-trip self-verification against Beat Saber's exact forward anchor pose.
    UnityEngine::Pose verifyPose{};
    if (!ComputeNativeAnchorPose(vrHelper, node, dstAltHandling, outPos, outRot, verifyPose)) {
        return false;
    }
    float const posErr = Vec3Dist(verifyPose.position, pTgt);
    double const rotErr = QuatAngleDeg(verifyPose.rotation, qTgt);
    if (!std::isfinite(posErr) || !std::isfinite(rotErr) ||
        posErr > kRoundTripPosTolM || rotErr > kRoundTripRotTolDeg) {
        PaperLogger.error("ExportSingleHand: round-trip check failed (posErr={:.4f}m, rotErr={:.4f}deg)",
                          posErr, rotErr);
        return false;
    }
    return true;
}

// Strict positive match: ONLY refresh active VRControllers bound to targetModel.
void RefreshActiveVRControllers(BeatSaber::GameSettings::ControllerProfilesModel* targetModel) {
    if (targetModel == nullptr) return;
    auto ctrlArr = UnityEngine::Resources::FindObjectsOfTypeAll<GlobalNamespace::VRController*>();
    if (!ctrlArr) return;
    for (auto* vc : ctrlArr) {
        if (!RawUnityAlive(vc) || !vc->get_isActiveAndEnabled()) continue;
        auto go = vc->get_gameObject();
        if (!RawUnityAlive(go.ptr()) || !go->get_activeInHierarchy()) continue;
        if (vc->_vrPlatformHelper == nullptr) continue;
        if (!vc->_viewAnchorTransform || !RawUnityAlive(vc->_viewAnchorTransform.ptr())) continue;
        if (!vc->_transformOffset || !RawUnityAlive(vc->_transformOffset.ptr())) continue;

        auto valOffsets = vc->_transformOffset.try_cast<GlobalNamespace::VRControllersValueSettingsOffsets>();
        if (!valOffsets.has_value() || !RawUnityAlive(valOffsets.value().ptr()) ||
            valOffsets.value()->_controllersProfile != targetModel) {
            continue;
        }
        try {
            vc->UpdateAnchorOffsetPose();
        } catch (...) {
            PaperLogger.warn("RefreshActiveVRControllers: UpdateAnchorOffsetPose threw on VRController");
        }
    }
}

bool ExceedsNativeSlider(UnityEngine::Vector3 const& pos) {
    constexpr float kEps = 1e-5f;
    return std::fabs(pos.x) > (kNativeSliderMaxM + kEps) ||
           std::fabs(pos.y) > (kNativeSliderMaxM + kEps) ||
           std::fabs(pos.z) > (kNativeSliderMaxM + kEps);
}

void ResetPendingExport() {
    if (g_pendingExport.model != nullptr && g_pendingExport.profilesTask) {
        auto* finishedPtr = g_pendingExport.profilesTask.ptr();
        if (auto* e = FindModelTaskEntry(g_pendingExport.model)) {
            for (auto it = e->activeSaveTasks.begin(); it != e->activeSaveTasks.end();) {
                if (!*it || it->ptr() == finishedPtr) {
                    it = e->activeSaveTasks.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    g_pendingExport.active = false;
    g_pendingExport.model = nullptr;
    g_pendingExport.profilesTask.clear();
    g_pendingExport.settingsTask.clear();
    g_pendingExport.needSettingsSave = false;
    g_pendingExport.settingsStartFailed = false;
    g_pendingExport.loggedPollQueryErr = false;
    g_pendingExport.profileNumber = 0;
    g_pendingExport.switchedFromDefault = false;
    g_pendingExport.posOverNativeSlider = false;
    g_pendingExport.slot = 0;
}

}  // namespace

// NO_CATCH hooks preserve Beat Saber's native managed IL2CPP exception propagation (never converting
// Il2CppExceptionWrapper into SAFE_ABORT / std::terminate), while isolating all mod C++ code in try/catch.
MAKE_HOOK_MATCH_NO_CATCH(
    ControllerProfilesModel_LoadAsync,
    &BeatSaber::GameSettings::ControllerProfilesModel::LoadAsync,
    System::Threading::Tasks::Task*,
    BeatSaber::GameSettings::ControllerProfilesModel* self) {
    auto* task = ControllerProfilesModel_LoadAsync(self);
    try {
        RecordNativeLoadTask(self, task);
    } catch (...) {
    }
    return task;
}

MAKE_HOOK_MATCH_NO_CATCH(
    ControllerProfilesModel_SaveAsync,
    &BeatSaber::GameSettings::ControllerProfilesModel::SaveAsync,
    System::Threading::Tasks::Task*,
    BeatSaber::GameSettings::ControllerProfilesModel* self) {
    auto* task = ControllerProfilesModel_SaveAsync(self);
    try {
        RecordNativeSaveTask(self, task);
    } catch (...) {
    }
    return task;
}

namespace NativeOffsetSync {

void InstallHooks() {
    INSTALL_HOOK(PaperLogger, ControllerProfilesModel_LoadAsync);
    INSTALL_HOOK(PaperLogger, ControllerProfilesModel_SaveAsync);
}

bool IsExportInFlight() {
    return g_pendingExport.active;
}

bool PollPendingExport(SyncResult& outResult) {
    // Periodically reap external completed LoadAsync/SaveAsync tasks so their GC roots are released.
    ReapAllModelTasksPeriodically();

    if (!g_pendingExport.active) return false;

    bool profilesDone = false;
    if (g_pendingExport.profilesTask) {
        try {
            profilesDone = g_pendingExport.profilesTask.ptr()->get_IsCompleted();
        } catch (...) {
            // Query exception does NOT mean the task finished: stay busy & retain GC roots.
            if (!g_pendingExport.loggedPollQueryErr) {
                g_pendingExport.loggedPollQueryErr = true;
                PaperLogger.warn("PollPendingExport: exception querying profilesTask.IsCompleted; staying busy");
            }
            return false;
        }
    } else {
        profilesDone = true;
    }

    bool settingsDone = true;
    if (g_pendingExport.settingsTask) {
        try {
            settingsDone = g_pendingExport.settingsTask.ptr()->get_IsCompleted();
        } catch (...) {
            if (!g_pendingExport.loggedPollQueryErr) {
                g_pendingExport.loggedPollQueryErr = true;
                PaperLogger.warn("PollPendingExport: exception querying settingsTask.IsCompleted; staying busy");
            }
            return false;
        }
    }

    if (!profilesDone || !settingsDone) {
        return false;
    }

    bool profilesFaulted = !g_pendingExport.profilesTask;
    bool profilesCanceled = false;
    if (g_pendingExport.profilesTask) {
        ObserveCompletedTask(g_pendingExport.profilesTask.ptr(),
                             "Export::ControllerProfilesModel::SaveAsync",
                             profilesFaulted, profilesCanceled);
    }

    bool settingsFaulted = g_pendingExport.settingsStartFailed;
    bool settingsCanceled = false;
    if (g_pendingExport.settingsTask) {
        ObserveCompletedTask(g_pendingExport.settingsTask.ptr(),
                             "Export::SettingsIO::SaveAsync",
                             settingsFaulted, settingsCanceled);
    }

    bool const profilesOk = !profilesFaulted && !profilesCanceled;
    bool const settingsOk = !g_pendingExport.needSettingsSave ||
                            (!g_pendingExport.settingsStartFailed &&
                             !settingsFaulted && !settingsCanceled);

    if (g_pendingExport.needSettingsSave && g_pendingExport.model != nullptr) {
        if (settingsOk) {
            g_modelsNeedingSettingsSave.erase(g_pendingExport.model);
        } else {
            // Keep model marked dirty so the next Export retry re-attempts SettingsIO::SaveAsync
            // even though selectedProfile is already modifiable in memory.
            g_modelsNeedingSettingsSave.insert(g_pendingExport.model);
        }
    }

    outResult = {};
    outResult.profileNumber = g_pendingExport.profileNumber;
    outResult.sourceSlot = g_pendingExport.slot;
    outResult.switchedFromDefault = g_pendingExport.switchedFromDefault;
    outResult.posOverNativeSlider = g_pendingExport.posOverNativeSlider;

    if (!profilesOk || !settingsOk) {
        outResult.ok = false;
        outResult.error = SyncError::SaveFailed;
        PaperLogger.error(
            "ExportToNative async save FAILED for slot {} -> Custom {} "
            "(profilesOk={}, settingsOk={}, settingsStartFailed={})",
            g_pendingExport.slot, g_pendingExport.profileNumber,
            profilesOk, settingsOk, g_pendingExport.settingsStartFailed);
    } else {
        outResult.ok = true;
        outResult.error = SyncError::None;
        PaperLogger.info(
            "ExportToNative async save COMPLETED for slot {} -> Custom {} (switchedFromDefault={}, over10cm={})",
            g_pendingExport.slot, g_pendingExport.profileNumber,
            g_pendingExport.switchedFromDefault, g_pendingExport.posOverNativeSlider);
    }

    ResetPendingExport();
    return true;
}

SyncResult ImportFromNative() {
    SyncResult res{};
    res.sourceSlot = GetTweakConfig().activeSlot;
    if (SceneTracker::IsInGameplay()) {
        PaperLogger.warn("ImportFromNative: refused during gameplay/transition");
        res.error = SyncError::InGameplay;
        return res;
    }
    if (g_pendingExport.active) {
        PaperLogger.warn("ImportFromNative: refused while native export save is in flight");
        res.error = SyncError::Busy;
        return res;
    }
    if (!IsActiveSlotTrusted()) {
        PaperLogger.warn("ImportFromNative: refused because active slot is untrusted");
        res.error = SyncError::UntrustedSlot;
        return res;
    }

    try {
        NativeContext ctx{};
        SyncError ctxErr = ResolveNativeContext(ctx, /*forWrite=*/false);
        if (ctxErr != SyncError::None) {
            res.error = ctxErr;
            return res;
        }

        auto* profile = ctx.model->get_selectedProfile();
        if (profile == nullptr) {
            PaperLogger.error("ImportFromNative: selectedProfile is null");
            res.error = SyncError::ModelNotReady;
            return res;
        }

        GestureController::CancelActiveGrab("UI import native offset");

        bool const altHandling = profile->get_alternativeHandling();
        auto const leftNative = profile->get_leftController();
        auto const rightNative = profile->get_rightController();

        HandTweakConfig nextLeft{};
        HandTweakConfig nextRight{};
        SyncError errL = ImportSingleHand(ctx.vrHelper, UnityEngine::XR::XRNode::LeftHand, altHandling, leftNative, nextLeft);
        if (errL != SyncError::None) {
            res.error = errL;
            return res;
        }
        SyncError errR = ImportSingleHand(ctx.vrHelper, UnityEngine::XR::XRNode::RightHand, altHandling, rightNative, nextRight);
        if (errR != SyncError::None) {
            res.error = errR;
            return res;
        }

        auto& cfg = GetTweakConfig();
        cfg.left = nextLeft;
        cfg.right = nextRight;

        OffsetController::Refresh();
        bool const saved = SaveTweakConfig();
        GameplayCalibrator::NotifyOffsetsChanged();

        res.ok = true;
        res.saveFailed = !saved;
        res.profileNumber = profile->modifiable ? (profile->index + 1) : 0;
        res.sourceSlot = cfg.activeSlot;
        res.error = saved ? SyncError::None : SyncError::SaveFailed;

        if (saved) {
            PaperLogger.info(
                "Imported native profile={} (alt={}) -> slot {}: "
                "L.pivot=({:.2f},{:.2f},{:.2f})cm L.z={:.2f}cm L.rot=({:.1f},{:.1f},{:.1f})deg | "
                "R.pivot=({:.2f},{:.2f},{:.2f})cm R.z={:.2f}cm R.rot=({:.1f},{:.1f},{:.1f})deg",
                res.profileNumber, altHandling, cfg.activeSlot,
                cfg.left.pivot.x * 100.0f, cfg.left.pivot.y * 100.0f, cfg.left.pivot.z * 100.0f,
                cfg.left.zOffset * 100.0f,
                cfg.left.rotationEuler.x, cfg.left.rotationEuler.y, cfg.left.rotationEuler.z,
                cfg.right.pivot.x * 100.0f, cfg.right.pivot.y * 100.0f, cfg.right.pivot.z * 100.0f,
                cfg.right.zOffset * 100.0f,
                cfg.right.rotationEuler.x, cfg.right.rotationEuler.y, cfg.right.rotationEuler.z);
        } else {
            PaperLogger.error(
                "ImportFromNative: applied native profile={} to slot {} in memory, but SaveTweakConfig() FAILED (retry scheduled)",
                res.profileNumber, cfg.activeSlot);
        }
    } catch (...) {
        PaperLogger.error("ImportFromNative: caught exception during native profile read");
        res.ok = false;
        res.error = SyncError::ModelNotReady;
    }
    return res;
}

SyncResult ExportToNative() {
    SyncResult res{};
    res.sourceSlot = GetTweakConfig().activeSlot;
    if (SceneTracker::IsInGameplay()) {
        PaperLogger.warn("ExportToNative: refused during gameplay/transition");
        res.error = SyncError::InGameplay;
        return res;
    }
    if (g_pendingExport.active) {
        PaperLogger.warn("ExportToNative: refused because a previous export save is still in flight");
        res.error = SyncError::Busy;
        return res;
    }
    if (!IsActiveSlotTrusted()) {
        PaperLogger.warn("ExportToNative: refused because active slot is untrusted");
        res.error = SyncError::UntrustedSlot;
        return res;
    }

    try {
        NativeContext ctx{};
        SyncError ctxErr = ResolveNativeContext(ctx, /*forWrite=*/true);
        if (ctxErr != SyncError::None) {
            res.error = ctxErr;
            return res;
        }

        auto* profiles = ctx.model->_profiles;
        int const oldSelectedIdx = ctx.model->get_selectedProfileIndex();
        auto* srcProfile = ctx.model->get_selectedProfile();
        if (srcProfile == nullptr) {
            PaperLogger.error("ExportToNative: selectedProfile is null");
            res.error = SyncError::ModelNotReady;
            return res;
        }

        // Capture source mode BEFORE any profile switch so ON and OFF stay 1:1 equivalent.
        bool const srcAlt = srcProfile->get_alternativeHandling();
        bool const needSwitch = !srcProfile->modifiable;
        bool const mustSaveSettings = needSwitch || (g_modelsNeedingSettingsSave.count(ctx.model) > 0);
        int targetIdx = oldSelectedIdx;
        BeatSaber::GameSettings::ControllerProfile* targetProfile = srcProfile;

        if (needSwitch) {
            int const count = profiles->get_Count();
            targetIdx = -1;
            for (int i = 0; i < count; ++i) {
                auto* candidate = profiles->get_Item(i);
                if (candidate != nullptr && candidate->modifiable) {
                    targetIdx = i;
                    targetProfile = candidate;
                    break;
                }
            }
            if (targetIdx < 0 || targetProfile == nullptr) {
                PaperLogger.error("ExportToNative: no modifiable native controller profile available");
                res.error = SyncError::ModelNotReady;
                return res;
            }
        }

        // Preserve source alternativeHandling mode on auto-switch from Default -> Custom 1
        // so neither CongXinJian ON nor OFF suffers a 14.81 mm Standard<->Alternative base jump.
        bool const dstAlt = srcAlt;

        // Cancel any active grab BEFORE reading slot offsets so preview values are never exported.
        GestureController::CancelActiveGrab("UI export native offset");

        // Compute & round-trip verify ALL math BEFORE mutating any native profile or selection state.
        auto const& cfg = GetTweakConfig();
        res.sourceSlot = cfg.activeSlot;
        UnityEngine::Vector3 leftPos{}, leftRot{};
        UnityEngine::Vector3 rightPos{}, rightRot{};
        if (!ExportSingleHand(ctx.vrHelper, UnityEngine::XR::XRNode::LeftHand, srcAlt, dstAlt, cfg.left, leftPos, leftRot) ||
            !ExportSingleHand(ctx.vrHelper, UnityEngine::XR::XRNode::RightHand, srcAlt, dstAlt, cfg.right, rightPos, rightRot)) {
            PaperLogger.error("ExportToNative: failed converting/verifying slot {} (srcAlt={}, dstAlt={})",
                              cfg.activeSlot, srcAlt, dstAlt);
            res.error = SyncError::InvalidMath;
            return res;
        }

        bool const overNativeSlider = ExceedsNativeSlider(leftPos) || ExceedsNativeSlider(rightPos);

        // Snapshot target profile & selection for atomic pre-enqueue rollback on synchronous failure.
        bool const oldTargetAlt = targetProfile->get_alternativeHandling();
        auto const oldTargetLeft = targetProfile->get_leftController();
        auto const oldTargetRight = targetProfile->get_rightController();

        auto rollbackPreDiskEnqueue = [&]() {
            try {
                targetProfile->set_alternativeHandling(oldTargetAlt);
                targetProfile->set_leftController(oldTargetLeft);
                targetProfile->set_rightController(oldTargetRight);
                if (needSwitch) {
                    ctx.model->UpdateSelectedProfile(oldSelectedIdx, true);
                } else {
                    targetProfile->RefreshControllers();
                }
                RefreshActiveVRControllers(ctx.model);
            } catch (...) {
                PaperLogger.error("ExportToNative: exception during pre-enqueue rollback");
            }
        };

        // Stage 1: Mutate targetProfile quietly (zero intermediate controller notifications) and
        // publish once via UpdateSelectedProfile (if switching) or RefreshControllers() (if same).
        System::Threading::Tasks::Task* profilesTask = nullptr;
        try {
            BeatSaber::GameSettings::Controller newLeft{leftPos, leftRot};
            BeatSaber::GameSettings::Controller newRight{rightPos, rightRot};
            targetProfile->set_alternativeHandling(dstAlt);
            targetProfile->set_leftController(newLeft);
            targetProfile->set_rightController(newRight);

            if (needSwitch) {
                ctx.model->UpdateSelectedProfile(targetIdx, true);
            } else {
                targetProfile->RefreshControllers();
            }

            profilesTask = ctx.model->SaveAsync();
            if (profilesTask == nullptr) {
                PaperLogger.error("ExportToNative: ControllerProfilesModel::SaveAsync returned null");
                rollbackPreDiskEnqueue();
                res.error = SyncError::SaveFailed;
                return res;
            }
        } catch (...) {
            PaperLogger.error("ExportToNative: synchronous exception before/during Profile SaveAsync; rolling back");
            rollbackPreDiskEnqueue();
            res.ok = false;
            res.error = SyncError::SaveFailed;
            return res;
        }

        // Stage 2: profilesTask is now enqueued on disk — do NOT blindly roll back memory if
        // SettingsIO::SaveAsync fails; adopt profilesTask into g_pendingExport and keep model marked
        // needing settings persistence so retry re-saves SettingsIO cleanly.
        System::Threading::Tasks::Task* settingsTask = nullptr;
        bool settingsStartFailed = false;
        if (mustSaveSettings) {
            g_modelsNeedingSettingsSave.insert(ctx.model);
            try {
                settingsTask = GlobalNamespace::SettingsIO::SaveAsync(
                    ctx.model->_fileModel->_fileStorage, ctx.settingsManager->settings);
                if (settingsTask == nullptr) {
                    PaperLogger.error("ExportToNative: SettingsIO::SaveAsync returned null (profilesTask already in flight)");
                    settingsStartFailed = true;
                }
            } catch (...) {
                PaperLogger.error("ExportToNative: synchronous exception starting SettingsIO::SaveAsync (profilesTask already in flight)");
                settingsStartFailed = true;
            }
        }

        // Adopt enqueued tasks into g_pendingExport IMMEDIATELY before non-critical controller
        // refreshes so a Unity Resources exception cannot orphan an already-started disk save.
        g_pendingExport.active = true;
        g_pendingExport.model = ctx.model;
        g_pendingExport.profilesTask = profilesTask;
        if (settingsTask != nullptr) {
            g_pendingExport.settingsTask = settingsTask;
        } else {
            g_pendingExport.settingsTask.clear();
        }
        g_pendingExport.needSettingsSave = mustSaveSettings;
        g_pendingExport.settingsStartFailed = settingsStartFailed;
        g_pendingExport.loggedPollQueryErr = false;
        g_pendingExport.profileNumber = targetProfile->index + 1;
        g_pendingExport.switchedFromDefault = needSwitch;
        g_pendingExport.posOverNativeSlider = overNativeSlider;
        g_pendingExport.slot = cfg.activeSlot;

        try {
            RefreshActiveVRControllers(ctx.model);
        } catch (...) {
            PaperLogger.warn("ExportToNative: non-fatal exception during RefreshActiveVRControllers (save remains tracked)");
        }

        PaperLogger.info(
            "ExportToNative started async save: slot {} -> native Custom {} "
            "(switched={}, saveSettings={}, settingsStartFailed={}, alt={}, over10cm={}): "
            "L.pos=({:.2f},{:.2f},{:.2f})cm L.rot=({:.1f},{:.1f},{:.1f})deg | "
            "R.pos=({:.2f},{:.2f},{:.2f})cm R.rot=({:.1f},{:.1f},{:.1f})deg",
            cfg.activeSlot, g_pendingExport.profileNumber,
            needSwitch, mustSaveSettings, settingsStartFailed, dstAlt, overNativeSlider,
            leftPos.x * 100.0f, leftPos.y * 100.0f, leftPos.z * 100.0f,
            leftRot.x, leftRot.y, leftRot.z,
            rightPos.x * 100.0f, rightPos.y * 100.0f, rightPos.z * 100.0f,
            rightRot.x, rightRot.y, rightRot.z);

        // If all started task(s) already completed synchronously, resolve immediately; otherwise return pending.
        SyncResult immediateRes{};
        if (PollPendingExport(immediateRes)) {
            return immediateRes;
        }

        res.ok = true;
        res.pending = true;
        res.profileNumber = g_pendingExport.profileNumber;
        res.sourceSlot = g_pendingExport.slot;
        res.switchedFromDefault = needSwitch;
        res.posOverNativeSlider = overNativeSlider;
        return res;
    } catch (...) {
        PaperLogger.error("ExportToNative: unexpected exception");
        res.ok = false;
        res.error = SyncError::ModelNotReady;
        return res;
    }
}

}  // namespace NativeOffsetSync
