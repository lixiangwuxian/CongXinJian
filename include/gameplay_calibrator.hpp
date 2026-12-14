#pragma once

#include "UnityEngine/Quaternion.hpp"
#include "UnityEngine/Vector3.hpp"
#include "UnityEngine/XR/XRNode.hpp"

namespace GameplayCalibrator {

// Called every frame from VRController::Update while in gameplay (before OffsetController::Apply),
// passing unified WORLD-space raw controller pose, playspace/room world rotation, and the
// controller's actual hardware zero-offset anchor position in VRController-local space.
void OnControllerFrame(UnityEngine::XR::XRNode node,
                       UnityEngine::Vector3 rawWorldPos,
                       UnityEngine::Quaternion rawWorldRot,
                       UnityEngine::Quaternion playspaceWorldRot,
                       UnityEngine::Vector3 hwAnchorLocalPos,
                       float dt);

// Called when controller tracking is invalid or pose is non-finite during gameplay.
void OnTrackingLost(UnityEngine::XR::XRNode node);

// Called from NoteController::SendNoteWasCutEvent for valid good cuts.
void OnNoteCut(bool isLeft,
               float timeDeviationSec,
               float cutDistanceToCenter,
               UnityEngine::Vector3 cutPointWorld,
               UnityEngine::Vector3 cutNormalWorld,
               UnityEngine::Vector3 notePosWorld,
               UnityEngine::Quaternion worldRotation,
               UnityEngine::Quaternion inverseWorldRotation);

// Called when entering a gameplay scene or restarting a song.
// allowLiveAutoCal is true only for Standard (Solo / Practice / Party) levels;
// live auto-tuning is additionally gated fail-closed on verified MetaCore score blocking.
void OnGameplayStart(bool allowLiveAutoCal = true);

// Called when returning to menu or unloading GameCore.
void OnGameplayEnd();

// Called when a gameplay Init hook threw before actually entering gameplay; rolls back
// session state and releases MetaCore score blocking immediately (no Finish hook runs).
void OnGameplayInitAborted();

// Called when Unity confirms MainMenu has loaded (safe point AFTER all gameplay
// Finish hooks—including BeatLeader/ScoreSaber—have completed score processing).
void OnReturnedToMenu();

// Clear previous-run live tune counters when user offsets or active slot change in menu.
void NotifyOffsetsChanged();

// Sync MetaCore score submission state (disabled during Standard gameplay when liveAutoCal
// is active or already ran; never re-disabled during non-Standard Finish unwinding).
void SyncScoreSubmission();

enum class ProtectionStatus {
    ReadyInMenu,        // MetaCore API resolved; will enforce blocking on Standard gameplay entry
    ActiveBlocked,      // Currently in gameplay and MetaCore confirms score submission disabled
    MissingMetaCore,    // MetaCore library or required score-submission symbols missing
    VerificationFailed  // MetaCore API present, but IsScoreSubmissionDisabled() returned false
};

// Detailed score-protection verification state for accurate UI feedback.
ProtectionStatus GetScoreProtectionStatus();

// True if MetaCore score-submission protection APIs are resolved and verified ready/active.
bool IsScoreProtectionVerified();

// Number of smooth live micro-adjustments committed during the most recent gameplay run (0=left, 1=right).
int GetLiveAdjustCount(int handIdx);

}  // namespace GameplayCalibrator
