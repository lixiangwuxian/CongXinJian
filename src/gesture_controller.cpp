#include "gesture_controller.hpp"

#include "config.hpp"
#include "gameplay_calibrator.hpp"
#include "gizmo_controller.hpp"
#include "main.hpp"
#include "offset_controller.hpp"
#include "rotation_point_tracker.hpp"
#include "scene_tracker.hpp"
#include "swing_analyzer.hpp"
#include "ui/settings_tab.hpp"

#include "GlobalNamespace/OVRInput.hpp"
#include "UnityEngine/Time.hpp"
#include "UnityEngine/Transform.hpp"
#include "UnityEngine/XR/XRNode.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace {

using XRNode = UnityEngine::XR::XRNode;
using Vec3 = UnityEngine::Vector3;
using Quat = UnityEngine::Quaternion;
using SteadyClock = std::chrono::steady_clock;

// Saber forward in VRController local space (from config.hpp constants)
const Vec3 kSaberFwd{kSaberFwdX, kSaberFwdY, kSaberFwdZ};

constexpr float kMaxPoseAgeSec = 0.10f;
constexpr float kMinPosDeltaM = 0.0005f;   // 0.5 mm threshold to count as modified
constexpr float kMinRotDeltaDeg = 0.10f;   // 0.10 deg threshold to count as modified

enum class State { Idle, AdjustingLeft, AdjustingRight };

State g_state = State::Idle;
AdjustmentMode g_grabMode = AdjustmentMode::None;            // locked at grab start
ControllerButton g_grabButton = ControllerButton::Trigger;   // locked at grab start
int g_grabSlot = 0;                                          // activeSlot locked at grab start

// Grab anchor: target hand's raw local pose at grab start
Vec3 g_grabPos{0, 0, 0};
Quat g_grabRot{0, 0, 0, 1};
HandTweakConfig g_storedConfig{};

// Saber local-rig position at grab start (for exact position compensation)
Vec3 g_saberRigPos{0, 0, 0};

// Last known raw local pose per hand + validity/freshness tracking
Vec3 g_lastRawPos[2] = {{0, 0, 0}, {0, 0, 0}};   // [0]=left, [1]=right
Quat g_lastRawRot[2] = {{0, 0, 0, 1}, {0, 0, 0, 1}};
bool g_hasPose[2] = {false, false};
SteadyClock::time_point g_poseTime[2]{};

// Trigger edge detection (for syncing UI dropdowns to config, menu-only)
bool g_btnWasDown[2] = {false, false};
// Assigned button edge detection (for grab start), with per-hand baseline tracking so
// rebinding to an already-held button never triggers a spurious grab rising edge.
bool g_btnHeldDown[2] = {false, false};
ControllerButton g_lastPolledButton[2] = {ControllerButton::Trigger, ControllerButton::Trigger};
bool g_btnBaselineValid[2] = {false, false};

// PositionAuto state
RotationPointTracker g_posAutoTracker;
bool g_posAutoAppliedPreview = false;

// SwingBenchmark state
SwingAnalyzer g_swingAnalyzer;

// RotationAuto state — ring buffer like Easy Offset
struct WeightedAxis { Vec3 v; float w; };
constexpr int kRotAutoMaxSamples = 300;
WeightedAxis g_rotAutoRing[kRotAutoMaxSamples];
int g_rotAutoRingHead = 0;
int g_rotAutoRingCount = 0;
Quat g_prevRot{0, 0, 0, 1};
bool g_hasPrevRotAuto = false;
int g_rotAutoFrameNum = 0;
Vec3 g_rotAutoPositiveDir{0, 0, 1};  // rig-space sign reference, set at grab start

int HandIndex(XRNode node) {
    return (node == XRNode::LeftHand) ? 0 : 1;
}

bool HasFreshPose(int hi) {
    if (hi < 0 || hi > 1 || !g_hasPose[hi]) return false;
    float age = std::chrono::duration<float>(SteadyClock::now() - g_poseTime[hi]).count();
    return age >= 0.0f && age <= kMaxPoseAgeSec;
}

float PosDeltaMeters(Vec3 a, Vec3 b) {
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    float dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

float QuatDeltaDeg(Quat a, Quat b) {
    double na = std::sqrt(static_cast<double>(a.x) * a.x + static_cast<double>(a.y) * a.y +
                          static_cast<double>(a.z) * a.z + static_cast<double>(a.w) * a.w);
    double nb = std::sqrt(static_cast<double>(b.x) * b.x + static_cast<double>(b.y) * b.y +
                          static_cast<double>(b.z) * b.z + static_cast<double>(b.w) * b.w);
    if (!std::isfinite(na) || !std::isfinite(nb) || na < 1e-12 || nb < 1e-12) {
        return 180.0f;
    }
    double ax = a.x / na, ay = a.y / na, az = a.z / na, aw = a.w / na;
    double bx = b.x / nb, by = b.y / nb, bz = b.z / nb, bw = b.w / nb;
    double rx = aw * bx - ax * bw - ay * bz + az * by;
    double ry = aw * by + ax * bz - ay * bw - az * bx;
    double rz = aw * bz - ax * by + ay * bx - az * bw;
    double rw = aw * bw + ax * bx + ay * by + az * bz;
    double vNorm = std::sqrt(rx * rx + ry * ry + rz * rz);
    return static_cast<float>(2.0 * std::atan2(vNorm, std::fabs(rw)) * (180.0 / 3.14159265358979323846));
}

bool HasMaterialOffsetChange(HandTweakConfig const& before, HandTweakConfig const& after) {
    return PosDeltaMeters(before.pivot, after.pivot) >= kMinPosDeltaM ||
           std::fabs(before.zOffset - after.zOffset) >= kMinPosDeltaM ||
           QuatDeltaDeg(before.rotation, after.rotation) >= kMinRotDeltaDeg;
}

// ── Button reading via OVRInput ─────────────────────────────────────────
bool IsButtonDown(ControllerButton btn, XRNode node) {
    auto ctrl = (node == XRNode::LeftHand)
                    ? GlobalNamespace::OVRInput_Controller::LTouch
                    : GlobalNamespace::OVRInput_Controller::RTouch;

    GlobalNamespace::OVRInput_RawButton raw;
    bool isLeft = (node == XRNode::LeftHand);

    switch (btn) {
    case ControllerButton::Trigger:
        raw = isLeft ? GlobalNamespace::OVRInput_RawButton::LIndexTrigger
                     : GlobalNamespace::OVRInput_RawButton::RIndexTrigger;
        break;
    case ControllerButton::Grip:
        raw = isLeft ? GlobalNamespace::OVRInput_RawButton::LHandTrigger
                     : GlobalNamespace::OVRInput_RawButton::RHandTrigger;
        break;
    case ControllerButton::PrimaryButton:
        raw = isLeft ? GlobalNamespace::OVRInput_RawButton::X
                     : GlobalNamespace::OVRInput_RawButton::A;
        break;
    case ControllerButton::SecondaryButton:
        raw = isLeft ? GlobalNamespace::OVRInput_RawButton::Y
                     : GlobalNamespace::OVRInput_RawButton::B;
        break;
    case ControllerButton::ThumbstickPress:
        raw = isLeft ? GlobalNamespace::OVRInput_RawButton::LThumbstick
                     : GlobalNamespace::OVRInput_RawButton::RThumbstick;
        break;
    }

    return GlobalNamespace::OVRInput::Get(raw, ctrl);
}

void CancelGrabInternal(char const* reason) {
    if (g_state == State::Idle) return;
    GizmoController::Hide();
    // Only restore g_storedConfig if the active slot has NOT already changed underneath us.
    if (GetTweakConfig().activeSlot == g_grabSlot) {
        auto& targetCfg = (g_state == State::AdjustingRight)
                              ? GetTweakConfig().right
                              : GetTweakConfig().left;
        targetCfg = g_storedConfig;
        OffsetController::Refresh();
    }
    g_posAutoAppliedPreview = false;
    g_state = State::Idle;
    g_grabSlot = 0;
    // Invalidate button edge baselines so any button held during cancel/rebind cannot
    // immediately fire a spurious rising edge, and schedule safe slider resync in menu.
    g_btnBaselineValid[0] = false;
    g_btnBaselineValid[1] = false;
    RequestSlidersSync();
    PaperLogger.info("Gesture grab cancelled ({})", reason ? reason : "unknown");
}

// ── Grab logic ──────────────────────────────────────────────────────────
void OnGrabStart(XRNode pressedNode) {
    auto& cfg = GetTweakConfig();
    int triggerIdx = HandIndex(pressedNode);
    int targetIdx = (pressedNode == XRNode::LeftHand) ? 1 : 0;

    // Require fresh, valid poses on BOTH trigger and target hands before starting a grab.
    if (!HasFreshPose(triggerIdx) || !HasFreshPose(targetIdx)) {
        PaperLogger.info("Gesture grab skipped: stale/missing pose (triggerFresh={} targetFresh={})",
                         HasFreshPose(triggerIdx), HasFreshPose(targetIdx));
        return;
    }

    // Flush any pending slider debounced save BEFORE entering preview state so a
    // debounced timer can never fire mid-grab and persist uncommitted gesture previews.
    FlushPendingConfigSave(/*force=*/true);

    auto mode = cfg.adjustmentMode;
    g_grabMode = mode;
    g_grabButton = cfg.assignedButton;
    g_grabSlot = cfg.activeSlot;

    // Always opposite-hand: press left → adjust right, press right → adjust left
    g_state = (pressedNode == XRNode::LeftHand) ? State::AdjustingRight : State::AdjustingLeft;

    g_grabPos = g_lastRawPos[targetIdx];
    g_grabRot = g_lastRawRot[targetIdx];

    auto& targetCfg = (g_state == State::AdjustingRight) ? cfg.right : cfg.left;
    g_storedConfig = targetCfg;
    g_posAutoAppliedPreview = false;

    {
        auto rot = g_storedConfig.rotation;
        Vec3 bladeOff{kSaberFwd.x * g_storedConfig.zOffset,
                      kSaberFwd.y * g_storedConfig.zOffset,
                      kSaberFwd.z * g_storedConfig.zOffset};
        auto rb = Quat::op_Multiply(rot, bladeOff);
        Vec3 translation = {
            g_storedConfig.pivot.x + rb.x,
            g_storedConfig.pivot.y + rb.y,
            g_storedConfig.pivot.z + rb.z,
        };
        auto rigOff = Quat::op_Multiply(g_grabRot, translation);
        g_saberRigPos = {
            g_grabPos.x + rigOff.x,
            g_grabPos.y + rigOff.y,
            g_grabPos.z + rigOff.z,
        };
    }

    if (mode == AdjustmentMode::PositionAuto) g_posAutoTracker.Reset();
    if (mode == AdjustmentMode::SwingBenchmark) g_swingAnalyzer.Reset();
    if (mode == AdjustmentMode::RotationAuto) {
        g_hasPrevRotAuto = false;
        g_rotAutoRingHead = 0;
        g_rotAutoRingCount = 0;
        g_rotAutoFrameNum = 0;
        auto storedFwd = Quat::op_Multiply(g_storedConfig.rotation, kSaberFwd);
        g_rotAutoPositiveDir = Quat::op_Multiply(g_grabRot, storedFwd);
    }

    GizmoController::Show(mode);

    PaperLogger.info("Gesture grab: trigger={} target={} mode={} slot={}",
                     pressedNode == XRNode::LeftHand ? "L" : "R",
                     g_state == State::AdjustingLeft ? "L" : "R",
                     AdjustmentModeToString(mode), g_grabSlot);
}

// Called with the TARGET hand's raw local AND raw world poses each frame.
void OnGrabUpdate(Vec3 rawLocalPos, Quat rawLocalRot, Vec3 rawWorldPos, Quat rawWorldRot) {
    auto& cfg = GetTweakConfig();
    if (cfg.activeSlot != g_grabSlot || !cfg.enabled) {
        CancelGrabInternal("slot/enable changed during grab");
        return;
    }

    int triggerIdx = (g_state == State::AdjustingRight) ? 0 : 1;
    int targetIdx = (g_state == State::AdjustingRight) ? 1 : 0;
    if (!HasFreshPose(triggerIdx) || !HasFreshPose(targetIdx)) {
        CancelGrabInternal("controller tracking stale during grab");
        return;
    }

    auto& targetCfg = (g_state == State::AdjustingRight) ? cfg.right : cfg.left;
    auto mode = g_grabMode;
    Vec3 gizmoExtraAxis{0, 0, 0};

    float dt = UnityEngine::Time::get_deltaTime();
    if (!std::isfinite(dt) || dt < 1e-6f) dt = 0.011f;

    if (mode == AdjustmentMode::Rotation || mode == AdjustmentMode::PosAndRot) {
        auto storedQuat = g_storedConfig.rotation;
        auto newQuat = Quat::op_Multiply(
            Quat::op_Multiply(Quat::Inverse(rawLocalRot), g_grabRot), storedQuat);
        targetCfg.rotation = newQuat;
        OffsetController::Refresh();
    }
    if (mode == AdjustmentMode::Position || mode == AdjustmentMode::PosAndRot) {
        auto curRot = targetCfg.rotation;
        Vec3 bladeOff{kSaberFwd.x * g_storedConfig.zOffset,
                      kSaberFwd.y * g_storedConfig.zOffset,
                      kSaberFwd.z * g_storedConfig.zOffset};
        auto rb = Quat::op_Multiply(curRot, bladeOff);

        Vec3 diff = {g_saberRigPos.x - rawLocalPos.x,
                     g_saberRigPos.y - rawLocalPos.y,
                     g_saberRigPos.z - rawLocalPos.z};
        auto newTranslation = Quat::op_Multiply(Quat::Inverse(rawLocalRot), diff);
        targetCfg.pivot = {
            newTranslation.x - rb.x,
            newTranslation.y - rb.y,
            newTranslation.z - rb.z,
        };
        OffsetController::Refresh();
    } else if (mode == AdjustmentMode::PositionAuto) {
        g_posAutoTracker.Update(rawLocalPos, rawLocalRot, dt);
        if (g_posAutoTracker.HasResult()) {
            auto origin = g_posAutoTracker.GetLocalOrigin();
            if (IsOffsetWithinBounds(origin)) {
                targetCfg.pivot = origin;
                g_posAutoAppliedPreview = true;
                OffsetController::Refresh();
            } else if (g_posAutoAppliedPreview) {
                targetCfg.pivot = g_storedConfig.pivot;
                g_posAutoAppliedPreview = false;
                OffsetController::Refresh();
            }
        } else if (g_posAutoAppliedPreview) {
            // Solve transitioned from valid -> invalid: immediately roll back preview pivot
            // so in-memory offsets stay consistent with HasResult() == false.
            targetCfg.pivot = g_storedConfig.pivot;
            g_posAutoAppliedPreview = false;
            OffsetController::Refresh();
        }
    } else if (mode == AdjustmentMode::SwingBenchmark) {
        // Use unified WORLD pose so SwingAnalyzer's +Y horizon reference is exact under any room rotation.
        g_swingAnalyzer.Update(rawWorldPos, rawWorldRot, targetCfg.pivot,
                               targetCfg.zOffset, targetCfg.rotation, dt);
        gizmoExtraAxis = g_swingAnalyzer.GetAverageLocalNormal();
    } else if (mode == AdjustmentMode::RotationAuto) {
        if (g_hasPrevRotAuto) {
            float angularVelDeg = Quat::Angle(g_prevRot, rawLocalRot) / dt;

            constexpr float kMinVel = 45.0f;
            constexpr float kMaxVel = 360.0f;

            if (angularVelDeg > kMinVel) {
                auto rigDelta = Quat::op_Multiply(rawLocalRot, Quat::Inverse(g_prevRot));
                float sinHalf = std::sqrt(
                    rigDelta.x * rigDelta.x +
                    rigDelta.y * rigDelta.y +
                    rigDelta.z * rigDelta.z);
                Vec3 rigAxis;
                if (sinHalf > 1e-6f) {
                    float invS = 1.0f / sinHalf;
                    rigAxis = {rigDelta.x * invS,
                               rigDelta.y * invS,
                               rigDelta.z * invS};
                } else {
                    rigAxis = {0, 0, 1};
                }

                float dotSign = g_rotAutoPositiveDir.x * rigAxis.x +
                                g_rotAutoPositiveDir.y * rigAxis.y +
                                g_rotAutoPositiveDir.z * rigAxis.z;
                if (dotSign < 0.0f)
                    rigAxis = {-rigAxis.x, -rigAxis.y, -rigAxis.z};

                auto localAxis = Quat::op_Multiply(Quat::Inverse(rawLocalRot), rigAxis);
                float weight = std::clamp((angularVelDeg - kMinVel) / (kMaxVel - kMinVel), 0.0f, 1.0f);

                g_rotAutoRing[g_rotAutoRingHead] = {localAxis, weight};
                g_rotAutoRingHead = (g_rotAutoRingHead + 1) % kRotAutoMaxSamples;
                if (g_rotAutoRingCount < kRotAutoMaxSamples) g_rotAutoRingCount++;
                g_rotAutoFrameNum++;

                Vec3 accum{0, 0, 0};
                float totalW = 0.0f;
                for (int i = 0; i < g_rotAutoRingCount; ++i) {
                    auto& e = g_rotAutoRing[i];
                    accum = {accum.x + e.v.x * e.w,
                             accum.y + e.v.y * e.w,
                             accum.z + e.v.z * e.w};
                    totalW += e.w;
                }

                if (totalW > 1e-6f) {
                    Vec3 measuredDir = {accum.x / totalW, accum.y / totalW, accum.z / totalW};
                    float len = std::sqrt(measuredDir.x * measuredDir.x +
                                          measuredDir.y * measuredDir.y +
                                          measuredDir.z * measuredDir.z);
                    if (len > 1e-6f) {
                        measuredDir = {measuredDir.x / len, measuredDir.y / len, measuredDir.z / len};

                        auto storedQuat = g_storedConfig.rotation;
                        auto grabDir = Quat::op_Multiply(storedQuat, kSaberFwd);
                        float dot = grabDir.x * measuredDir.x +
                                    grabDir.y * measuredDir.y +
                                    grabDir.z * measuredDir.z;
                        Vec3 target = measuredDir;
                        if (dot < 0.0f)
                            target = {-measuredDir.x, -measuredDir.y, -measuredDir.z};

                        auto align = Quat::FromToRotation(grabDir, target);
                        auto newRot = Quat::op_Multiply(align, storedQuat);
                        targetCfg.rotation = newRot;
                        gizmoExtraAxis = measuredDir;
                        OffsetController::Refresh();
                    }
                }
            }
        }
        g_prevRot = rawLocalRot;
        g_hasPrevRotAuto = true;
    }

    // Gizmo uses world-space LineRenderer, so always pass raw WORLD pose.
    GizmoController::Update(rawWorldPos, rawWorldRot, targetCfg.rotation,
                            targetCfg.pivot, gizmoExtraAxis);
}

void OnGrabEnd() {
    auto& cfg = GetTweakConfig();
    if (cfg.activeSlot != g_grabSlot) {
        CancelGrabInternal("slot mismatch on grab end");
        return;
    }

    // Verify BOTH hands still have fresh, active tracking before committing any preview
    // (catches a target controller going disabled/stopped while the trigger hand kept updating).
    if (!HasFreshPose(0) || !HasFreshPose(1)) {
        CancelGrabInternal("hand tracking stale/disabled at grab end");
        return;
    }

    GizmoController::Hide();
    auto mode = g_grabMode;
    bool isLeft = (g_state == State::AdjustingLeft);
    auto& targetCfg = isLeft ? cfg.left : cfg.right;
    bool modifiedOffsets = false;

    if (mode == AdjustmentMode::PositionAuto) {
        if (g_posAutoTracker.HasResult()) {
            auto origin = g_posAutoTracker.GetLocalOrigin();
            if (IsOffsetWithinBounds(origin)) {
                targetCfg.pivot = origin;
                OffsetController::Refresh();
                modifiedOffsets = HasMaterialOffsetChange(g_storedConfig, targetCfg);
                if (!modifiedOffsets) {
                    targetCfg.pivot = g_storedConfig.pivot;
                    OffsetController::Refresh();
                } else {
                    PaperLogger.info("PositionAuto: pivot=({:.3f},{:.3f},{:.3f})",
                                     origin.x, origin.y, origin.z);
                }
            } else {
                targetCfg.pivot = g_storedConfig.pivot;
                OffsetController::Refresh();
                PaperLogger.warn("PositionAuto: computed pivot ({:.3f},{:.3f},{:.3f})m exceeds +-50cm bounds (rolled back)",
                                 origin.x, origin.y, origin.z);
            }
        } else {
            // Ensure any earlier preview pivot is fully rolled back.
            targetCfg.pivot = g_storedConfig.pivot;
            OffsetController::Refresh();
            PaperLogger.info("PositionAuto: not enough rotation data (rolled back)");
        }
    } else if (mode == AdjustmentMode::SwingBenchmark) {
        if (g_swingAnalyzer.HasValidSwing()) {
            float curveBefore = g_swingAnalyzer.GetSwingCurveDeg(isLeft);
            float tipDevCm = g_swingAnalyzer.GetTipDeviationMeters() * 100.0f;
            float swingArcDeg = g_swingAnalyzer.GetFullSwingAngleDeg();
            bool ok = false;
            auto fixedRot = g_swingAnalyzer.ComputeFixedRotation(targetCfg.rotation, ok);
            if (ok && QuatDeltaDeg(g_storedConfig.rotation, fixedRot) >= kMinRotDeltaDeg) {
                targetCfg.rotation = fixedRot;
                SyncEulerFromQuat(targetCfg);
                OffsetController::Refresh();
                modifiedOffsets = true;
                PaperLogger.info(
                    "SwingBenchmark applied ({}): curveBefore={:+.2f} deg, tipWobble={:.2f} cm, "
                    "arc={:.1f} deg, samples={}, finalEuler=({:.1f},{:.1f},{:.1f})",
                    isLeft ? "L" : "R", curveBefore, tipDevCm, swingArcDeg,
                    g_swingAnalyzer.GetSampleCount(),
                    targetCfg.rotationEuler.x, targetCfg.rotationEuler.y, targetCfg.rotationEuler.z);
            } else {
                PaperLogger.info("SwingBenchmark: no actionable rotation change");
            }
        } else {
            PaperLogger.info(
                "SwingBenchmark: swing invalid/too short (arc={:.1f} deg, samples={}); not applied",
                g_swingAnalyzer.GetFullSwingAngleDeg(), g_swingAnalyzer.GetSampleCount());
        }
    } else if (mode == AdjustmentMode::RotationAuto) {
        if (g_rotAutoRingCount > 0 && HasMaterialOffsetChange(g_storedConfig, targetCfg)) {
            SyncEulerFromQuat(targetCfg);
            modifiedOffsets = true;
            PaperLogger.info("RotationAuto: samples={} finalEuler=({:.1f},{:.1f},{:.1f})",
                             g_rotAutoRingCount,
                             targetCfg.rotationEuler.x, targetCfg.rotationEuler.y, targetCfg.rotationEuler.z);
        } else {
            targetCfg = g_storedConfig;
            OffsetController::Refresh();
            PaperLogger.info("RotationAuto: no actionable change");
        }
    } else if (mode == AdjustmentMode::Position ||
               mode == AdjustmentMode::Rotation ||
               mode == AdjustmentMode::PosAndRot) {
        if (!IsOffsetWithinBounds(targetCfg.pivot) || !IsScalarOffsetWithinBounds(targetCfg.zOffset)) {
            PaperLogger.warn("Gesture grab rejected: pivot=({:.3f},{:.3f},{:.3f})m z={:.3f}m exceeds +-50cm bounds (rolled back)",
                             targetCfg.pivot.x, targetCfg.pivot.y, targetCfg.pivot.z, targetCfg.zOffset);
            targetCfg = g_storedConfig;
            OffsetController::Refresh();
        } else if (HasMaterialOffsetChange(g_storedConfig, targetCfg)) {
            SyncEulerFromQuat(targetCfg);
            modifiedOffsets = true;
        } else {
            targetCfg = g_storedConfig;
            OffsetController::Refresh();
        }
    }

    PaperLogger.info("Gesture grab ended (modified={})", modifiedOffsets);
    g_posAutoAppliedPreview = false;
    g_state = State::Idle;
    g_grabSlot = 0;

    if (modifiedOffsets) {
        if (!SaveTweakConfig()) {
            if (IsActiveSlotTrusted()) {
                PaperLogger.error("GestureController: SaveTweakConfig failed after grab commit (retry scheduled)");
            } else {
                PaperLogger.warn("GestureController: SaveTweakConfig skipped after grab commit (read-only protection)");
            }
        }
        GameplayCalibrator::NotifyOffsetsChanged();
        SyncSlidersFromConfig();
        RefreshGameplayCalUI();
    } else {
        // Any mid-grab preview was rolled back to g_storedConfig; schedule slider sync
        // so SettingsTab never retains stale preview values after a no-op release.
        RequestSlidersSync();
    }
}

}  // namespace

namespace GestureController {

void OnTrackingLost(XRNode node) {
    if (node != XRNode::LeftHand && node != XRNode::RightHand) return;
    int hi = HandIndex(node);
    g_hasPose[hi] = false;
    g_btnHeldDown[hi] = false;
    g_btnBaselineValid[hi] = false;
    if (g_state != State::Idle) {
        CancelGrabInternal("controller tracking lost");
    }
}

void CancelActiveGrab(char const* reason) {
    CancelGrabInternal(reason);
}

void OnControllerUpdate(XRNode node,
                        Vec3 rawLocalPos, Quat rawLocalRot,
                        Vec3 rawWorldPos, Quat rawWorldRot,
                        float /*triggerVal*/) {
    if (node != XRNode::LeftHand && node != XRNode::RightHand) return;

    int hi = HandIndex(node);
    // If this hand experienced an update gap > kMaxPoseAgeSec (e.g., temporary disable/suspension),
    // cancel any active grab AND invalidate its button edge baseline BEFORE refreshing its timestamp.
    bool const poseWasStale = !HasFreshPose(hi);
    if (g_state != State::Idle && poseWasStale) {
        CancelGrabInternal("hand pose gap exceeded freshness limit");
    }
    if (poseWasStale) {
        g_btnBaselineValid[hi] = false;
    }

    g_lastRawPos[hi] = rawLocalPos;
    g_lastRawRot[hi] = rawLocalRot;
    g_hasPose[hi] = true;
    g_poseTime[hi] = SteadyClock::now();

    // Never touch menu UI dropdowns or run gesture grabs outside confirmed MainMenu.
    bool inMenu = SceneTracker::IsInMenu();
    if (!inMenu) {
        if (g_state != State::Idle) {
            CancelGrabInternal("left menu");
        }
        g_btnHeldDown[hi] = false;
        g_btnWasDown[hi] = false;
        g_btnBaselineValid[hi] = false;
        return;
    }

    // Flush pending global config retries at any time (never touches slot files),
    // and only flush debounced slot offset saves while Idle so gesture previews never leak to disk.
    if (g_state == State::Idle) {
        FlushPendingConfigSave(/*force=*/false);
    } else {
        FlushPendingGlobalSave(/*force=*/false);
    }

    auto& cfg = GetTweakConfig();

    // Sync config from menu dropdowns on trigger edges (MainMenu only).
    bool triggerDown = IsButtonDown(ControllerButton::Trigger, node);
    if (triggerDown != g_btnWasDown[hi]) {
        g_btnWasDown[hi] = triggerDown;
        SyncDropdownsToConfig();
    }

    FlushPendingSettingsTabRefresh();

    bool active = cfg.enabled && cfg.adjustmentMode != AdjustmentMode::None;
    // If gesture mode, enabled flag, or assigned button changed while a grab is active,
    // CANCEL (restore pre-grab config) instead of interpreting button mismatch as release!
    if (g_state != State::Idle &&
        (!active || cfg.adjustmentMode != g_grabMode || cfg.assignedButton != g_grabButton)) {
        CancelGrabInternal("gesture config changed mid-grab");
    }

    ControllerButton const activeBtn = (g_state != State::Idle) ? g_grabButton : cfg.assignedButton;
    bool const rawBtnDown = IsButtonDown(activeBtn, node);
    bool btnDown = false;
    bool btnJustPressed = false;
    if (!active) {
        // Keep physical button state decoupled from active gating AND invalidate edge baseline
        // so enabling gesture mode while the button is already held never synthesizes a false rising edge.
        g_lastPolledButton[hi] = activeBtn;
        g_btnHeldDown[hi] = rawBtnDown;
        g_btnBaselineValid[hi] = false;
    } else {
        btnDown = rawBtnDown;
        if (!g_btnBaselineValid[hi] || g_lastPolledButton[hi] != activeBtn) {
            // Re-baseline held state on button rebind / menu re-entry / mode activation /
            // tracking recovery / post-cancel so an already-held button never synthesizes
            // a false rising edge.
            g_lastPolledButton[hi] = activeBtn;
            g_btnHeldDown[hi] = rawBtnDown;
            g_btnBaselineValid[hi] = true;
        } else {
            btnJustPressed = rawBtnDown && !g_btnHeldDown[hi];
            g_btnHeldDown[hi] = rawBtnDown;
        }
    }

    if (btnJustPressed) {
        PaperLogger.info("Button pressed: node={} mode={} active={} state={}",
                         (int)node, AdjustmentModeToString(cfg.adjustmentMode),
                         active, (int)g_state);
    }

    switch (g_state) {
    case State::Idle:
        if (btnJustPressed) OnGrabStart(node);
        break;

    case State::AdjustingRight:
        if (node == XRNode::LeftHand && !btnDown) {
            OnGrabEnd();
        }
        if (node == XRNode::RightHand && g_state == State::AdjustingRight) {
            OnGrabUpdate(rawLocalPos, rawLocalRot, rawWorldPos, rawWorldRot);
        }
        break;

    case State::AdjustingLeft:
        if (node == XRNode::RightHand && !btnDown) {
            OnGrabEnd();
        }
        if (node == XRNode::LeftHand && g_state == State::AdjustingLeft) {
            OnGrabUpdate(rawLocalPos, rawLocalRot, rawWorldPos, rawWorldRot);
        }
        break;
    }
}

bool IsAdjusting() {
    return g_state != State::Idle;
}

}  // namespace GestureController
