#pragma once

// BSML-driven settings panel shown as a tab in the GameplaySetup view
// (the panel on the left side of the Solo / Online / Campaign song browsers).
// Every slider edit mutates the in-memory config, persists it to disk, and
// refreshes the offset cache so the change is visible on the sabers live.
void RegisterSettingsTab();

// Destroy and rebuild the settings tab UI (e.g. after language change).
void RebuildSettingsTab();

// Read current dropdown selections and update config. Call before
// checking config values that depend on dropdowns (mode, button).
void SyncDropdownsToConfig();

// Push the currently selected hand's config values back into the UI sliders.
// Safe to call even if the settings tab hasn't been constructed yet.
void SyncSlidersFromConfig();

// Mark the gameplay auto-calibration UI dirty (safe during scene teardown;
// actual Unity widget updates are deferred until the tab is live in menu).
void RefreshGameplayCalUI();

// Schedule a safe menu-frame slider/UI sync without clearing calibration notices
// (e.g. after cancelling an active gesture grab whose preview values were rolled back).
void RequestSlidersSync();

// Flush any deferred UI refresh when safely back in the menu scene.
void FlushPendingSettingsTabRefresh();
