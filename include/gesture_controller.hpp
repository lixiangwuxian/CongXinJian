#pragma once

#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Vector3.hpp"
#include "UnityEngine/XR/XRNode.hpp"

// Gesture-based saber offset adjustment (MainMenu ONLY).
//
// Call OnControllerUpdate() from the VRController.Update hook BEFORE
// OffsetController::Apply() — so we read raw (un-offset) poses.
namespace GestureController {

/// Called once per VRController.Update for each hand.
/// \param node         Which hand (LeftHand / RightHand).
/// \param rawLocalPos  The controller's local position BEFORE our offset.
/// \param rawLocalRot  The controller's local rotation BEFORE our offset.
/// \param rawWorldPos  The controller's world position BEFORE our offset.
/// \param rawWorldRot  The controller's world rotation BEFORE our offset.
/// \param triggerVal   Trigger axis value from IVRPlatformHelper (0..1).
void OnControllerUpdate(::UnityEngine::XR::XRNode node,
                        ::UnityEngine::Vector3 rawLocalPos,
                        ::UnityEngine::Quaternion rawLocalRot,
                        ::UnityEngine::Vector3 rawWorldPos,
                        ::UnityEngine::Quaternion rawWorldRot,
                        float triggerVal);

/// Called when controller tracking is invalid or pose is non-finite.
void OnTrackingLost(::UnityEngine::XR::XRNode node);

/// Cancel any active menu gesture grab and restore pre-grab offsets (when still on the same slot).
void CancelActiveGrab(char const* reason = "cancelled");

/// True while a gesture grab is active (any hand).
bool IsAdjusting();

}  // namespace GestureController
