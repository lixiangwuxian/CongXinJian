#pragma once

namespace NativeOffsetSync {

enum class SyncError {
    None,
    UntrustedSlot,
    InGameplay,
    Busy,
    SettingsOpen,
    ModelNotReady,
    OutOfRange,
    InvalidMath,
    SaveFailed,
};

struct SyncResult {
    bool ok{false};
    bool pending{false};             // Export started async save; poll PollPendingExport() for completion
    bool saveFailed{false};          // Import applied in-memory, but local SaveTweakConfig() failed (retry scheduled)
    int profileNumber{0};            // 0 = Built-in Default, 1..5 = Custom 1..5
    int sourceSlot{0};               // 1..kSlotCount — originating slot for Import/Export reporting
    bool switchedFromDefault{false}; // Export auto-switched from read-only Default -> Custom N
    bool posOverNativeSlider{false}; // Export had >=1 position axis exceeding +-10 cm native UI slider cap
    SyncError error{SyncError::None};
};

// Install NO_CATCH hooks on ControllerProfilesModel::LoadAsync / SaveAsync to track in-flight native I/O
// per model instance without intercepting or aborting original managed IL2CPP exceptions.
void InstallHooks();

// True while an async native export save task is still running.
bool IsExportInFlight();

// Non-blocking main-thread poll for an in-flight async export.
// Returns true on the frame the export transitions from pending to finished, populating outResult.
bool PollPendingExport(SyncResult& outResult);

// Import Beat Saber's currently selected native ControllerProfile into the active CongXinJian slot.
// Computes the exact rigid transform (decomposing into pivot + zOffset within +-kMaxOffsetMeters, or
// rejecting genuinely out-of-range profiles without silent truncation) so CongXinJian ON matches OFF 1:1.
SyncResult ImportFromNative();

// Export the active CongXinJian slot into Beat Saber's currently selected modifiable ControllerProfile
// (auto-selecting Custom 1 if Built-in Default is active while preserving source alternativeHandling
// and committing fields quietly before a single notification), asynchronously saves ControllerProfiles.dat
// (and settings whenever selectedProfile changed or a prior settings save failed), and refreshes bound VRControllers.
SyncResult ExportToNative();

}  // namespace NativeOffsetSync
