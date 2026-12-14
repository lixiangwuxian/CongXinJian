#include "main.hpp"
#include "config.hpp"
#include "gameplay_calibrator.hpp"
#include "gesture_controller.hpp"
#include "native_offset_sync.hpp"
#include "offset_controller.hpp"
#include "scene_tracker.hpp"

#include "GlobalNamespace/IVRPlatformHelper.hpp"
#include "GlobalNamespace/VRController.hpp"
#include "GlobalNamespace/VRControllerTransformOffset.hpp"
#include "GlobalNamespace/VRControllersValueSettingsOffsets.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Time.hpp"
#include "UnityEngine/Transform.hpp"
#include "UnityEngine/Vector3.hpp"
#include "UnityEngine/XR/XRNode.hpp"

#include <cmath>
#include <unordered_map>

namespace {

bool g_loggedLeft = false;
bool g_loggedRight = false;
bool g_loggedNativeBypass = false;
bool g_enabledInit = false;
bool g_lastEnabled = false;
uint32_t g_enabledGen = 0;
std::unordered_map<GlobalNamespace::VRController*, uint32_t> g_controllerGen;

void LogNativeBypassOnce() {
    if (!g_loggedNativeBypass) {
        g_loggedNativeBypass = true;
        PaperLogger.info("Native Beat Saber controller offset ignored (CongXinJian enabled)");
    }
}

bool IsFiniteVec3(UnityEngine::Vector3 const& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

bool IsValidQuat(UnityEngine::Quaternion const& q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return std::isfinite(n2) && n2 > 1e-6f;
}

void LogChildren(::UnityW<::UnityEngine::Transform> transform, int nodeInt) {
    int childCount = transform->get_childCount();
    PaperLogger.info("VRController children (node={}): count={}", nodeInt, childCount);
    for (int i = 0; i < childCount; i++) {
        auto child = transform->GetChild(i);
        if (!child) continue;
        auto name = child->get_gameObject()->get_name();
        auto lp = child->get_localPosition();
        auto lr = child->get_localRotation();
        auto fwd = UnityEngine::Quaternion::op_Multiply(lr, UnityEngine::Vector3{0, 0, 1});
        PaperLogger.info("  child[{}] name='{}' localPos=({:.3f},{:.3f},{:.3f}) localRot=({:.4f},{:.4f},{:.4f},{:.4f}) fwd=({:.3f},{:.3f},{:.3f})",
                         i, static_cast<std::string>(StringW(name)).c_str(),
                         lp.x, lp.y, lp.z,
                         lr.x, lr.y, lr.z, lr.w,
                         fwd.x, fwd.y, fwd.z);
    }
}

}  // namespace

// Ignore Beat Saber's built-in Controller Settings offsets whenever CongXinJian
// is enabled, while preserving hardware-native Quest controller tracking poses
// from IVRPlatformHelper and leaving saved native settings untouched.
MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_positionOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_positionOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_positionOffset(self);
}

MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_rotationOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_rotationOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_rotationOffset(self);
}

MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_leftPositionOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_leftPositionOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_leftPositionOffset(self);
}

MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_leftRotationOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_leftRotationOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_leftRotationOffset(self);
}

MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_rightPositionOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_rightPositionOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_rightPositionOffset(self);
}

MAKE_HOOK_MATCH(VRControllersValueSettingsOffsets_get_rightRotationOffset,
                &GlobalNamespace::VRControllersValueSettingsOffsets::get_rightRotationOffset,
                UnityEngine::Vector3,
                GlobalNamespace::VRControllersValueSettingsOffsets* self) {
    if (GetTweakConfig().enabled) {
        LogNativeBypassOnce();
        return UnityEngine::Vector3{0.0f, 0.0f, 0.0f};
    }
    return VRControllersValueSettingsOffsets_get_rightRotationOffset(self);
}

MAKE_HOOK_MATCH(VRController_OnDisable, &GlobalNamespace::VRController::OnDisable, void,
                GlobalNamespace::VRController* self) {
    if (self != nullptr) {
        g_controllerGen.erase(self);
        auto node = self->_node;
        GestureController::OnTrackingLost(node);
        if (SceneTracker::IsInGameplay()) {
            GameplayCalibrator::OnTrackingLost(node);
        }
    }
    VRController_OnDisable(self);
}

MAKE_HOOK_MATCH(VRController_Update, &GlobalNamespace::VRController::Update, void,
                GlobalNamespace::VRController* self) {
    VRController_Update(self);

    if (self == nullptr) return;
    SceneTracker::ReconcileIfStuckInMenu();

    // If CongXinJian's enabled toggle changed, immediately refresh every active
    // VRController's anchor pose so native game offsets are ignored/restored live.
    bool enabled = GetTweakConfig().enabled;
    if (!g_enabledInit) {
        g_enabledInit = true;
        g_lastEnabled = enabled;
    } else if (enabled != g_lastEnabled) {
        g_lastEnabled = enabled;
        ++g_enabledGen;
        PaperLogger.info("CongXinJian enabled changed to {} — refreshing VRController anchors", enabled);
    }

    auto it = g_controllerGen.find(self);
    bool needsAnchorRefresh = (it == g_controllerGen.end()) || (it->second != g_enabledGen);
    bool hasViewAnchor = self->_viewAnchorTransform &&
                         UnityEngine::Object::op_Implicit_bool(self->_viewAnchorTransform.ptr());
    bool hasTransformOffset = self->_transformOffset &&
                              UnityEngine::Object::op_Implicit_bool(self->_transformOffset.ptr());
    if (needsAnchorRefresh && self->_vrPlatformHelper != nullptr && hasViewAnchor && hasTransformOffset) {
        // Only record g_enabledGen AFTER all prerequisites (including _transformOffset, which
        // VRController::TryGetControllerOffset unconditionally dereferences at 0x39d1d7c) are ready,
        // so a transient null helper/anchor/offset retries cleanly on the next frame.
        self->UpdateAnchorOffsetPose();
        if (g_controllerGen.size() > 64) {
            g_controllerGen.clear();
        }
        g_controllerGen[self] = g_enabledGen;
    }

    auto node = self->_node;
    ::UnityW<::UnityEngine::Transform> transform = self->get_transform();
    if (!transform) return;

    // Log children once for both hands
    if (node == UnityEngine::XR::XRNode::LeftHand && !g_loggedLeft) {
        g_loggedLeft = true;
        LogChildren(transform, (int)node);
    }
    if (node == UnityEngine::XR::XRNode::RightHand && !g_loggedRight) {
        g_loggedRight = true;
        LogChildren(transform, (int)node);
    }

    // Validate controller tracking state and pose finiteness before feeding calibrators.
    bool poseValid = self->get_poseValid();
    auto rawLocalPos = transform->get_localPosition();
    auto rawLocalRot = transform->get_localRotation();
    auto rawWorldPos = transform->get_position();
    auto rawWorldRot = transform->get_rotation();
    UnityEngine::Quaternion playspaceWorldRot{0.0f, 0.0f, 0.0f, 1.0f};
    if (auto parent = transform->get_parent()) {
        auto pr = parent->get_rotation();
        if (IsValidQuat(pr)) {
            playspaceWorldRot = pr;
        }
    }

    bool finitePose = poseValid &&
                      IsFiniteVec3(rawLocalPos) && IsValidQuat(rawLocalRot) &&
                      IsFiniteVec3(rawWorldPos) && IsValidQuat(rawWorldRot);

    if (!finitePose) {
        GestureController::OnTrackingLost(node);
        if (SceneTracker::IsInGameplay()) {
            GameplayCalibrator::OnTrackingLost(node);
        }
        // Beat Saber 1.40.8 VRController::Update (libil2cpp RVA 0x39d1a90) unconditionally
        // calls Transform::SetLocalPositionAndRotation(pos, rot) on EVERY frame even when
        // poseValid == false (using _lastTrackedPosition/_lastTrackedRotation fallback),
        // so OffsetController::Apply never stacks across frames on finite fallback poses.
        if (IsFiniteVec3(rawLocalPos) && IsValidQuat(rawLocalRot)) {
            OffsetController::Apply(node, transform);
        }
        return;
    }

    // Feed gesture controller BEFORE applying offsets so it sees raw poses.
    float triggerVal = 0.0f;
    auto* helper = self->_vrPlatformHelper;
    if (helper != nullptr) {
        triggerVal = helper->GetTriggerValue(node);
    }
    GestureController::OnControllerUpdate(
        node, rawLocalPos, rawLocalRot, rawWorldPos, rawWorldRot, triggerVal);

    // During gameplay, record biomechanical invariants in unified WORLD space
    // (matching NoteCutInfo world coordinates even under arbitrary room offset/rotation),
    // along with playspaceWorldRot and the exact hardware zero-offset anchor local position.
    if (SceneTracker::IsInGameplay()) {
        UnityEngine::Vector3 hwAnchorLocalPos{
            (node == UnityEngine::XR::XRNode::LeftHand) ? -0.005f : 0.005f,
            kMenuHandleOffY,
            kMenuHandleOffZ,
        };
        if (hasViewAnchor) {
            auto lp = self->_viewAnchorTransform->get_localPosition();
            if (IsFiniteVec3(lp)) {
                hwAnchorLocalPos = lp;
            }
        }
        GameplayCalibrator::OnControllerFrame(
            node, rawWorldPos, rawWorldRot, playspaceWorldRot, hwAnchorLocalPos,
            UnityEngine::Time::get_deltaTime());
    }

    // Apply the config-driven local offset (may have been modified by gesture or live cal).
    OffsetController::Apply(node, transform);
}

void InstallVRControllerHooks() {
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_positionOffset);
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_rotationOffset);
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_leftPositionOffset);
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_leftRotationOffset);
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_rightPositionOffset);
    INSTALL_HOOK(PaperLogger, VRControllersValueSettingsOffsets_get_rightRotationOffset);
    INSTALL_HOOK(PaperLogger, VRController_OnDisable);
    INSTALL_HOOK(PaperLogger, VRController_Update);
}
