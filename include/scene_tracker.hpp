#pragma once

// Tracks whether we're confirmed in the MainMenu scene or in active gameplay
// (Solo / Practice / Campaign / Multiplayer / Tutorial).
// Gesture-based adjustment and menu UI access are ONLY allowed when IsInMenu() is true.
namespace SceneTracker {
    bool IsInMenu();
    bool IsInGameplay();
    // Main-thread reconciliation that recovers orphaned level transitions (e.g. if PushScenes
    // rejected or failed asynchronously before loading GameCore while still in MainMenu).
    void ReconcileIfStuckInMenu();
    void InstallHooks();
}
