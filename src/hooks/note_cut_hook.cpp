#include "gameplay_calibrator.hpp"
#include "main.hpp"
#include "scene_tracker.hpp"

#include "GlobalNamespace/NoteController.hpp"
#include "GlobalNamespace/NoteCutInfo.hpp"
#include "GlobalNamespace/NoteData.hpp"
#include "GlobalNamespace/SaberType.hpp"

MAKE_HOOK_MATCH(NoteController_SendNoteWasCutEvent,
                &GlobalNamespace::NoteController::SendNoteWasCutEvent,
                void,
                GlobalNamespace::NoteController* self,
                ByRef<GlobalNamespace::NoteCutInfo> noteCutInfo) {
    NoteController_SendNoteWasCutEvent(self, noteCutInfo);

    if (!SceneTracker::IsInGameplay()) {
        return;
    }

    auto const& info = *noteCutInfo;
    if (!info.speedOK || !info.directionOK || !info.saberTypeOK || info.wasCutTooSoon) {
        return;
    }

    // Filter out bombs (1) and burst-slider chain links (3); keep Normal (0) and BurstSliderHead (2).
    if (info.noteData != nullptr) {
        int gt = info.noteData->____gameplayType_k__BackingField.value__;
        if (gt == 1 || gt == 3) {
            return;
        }
    }

    bool isLeft = (info.saberType == GlobalNamespace::SaberType::SaberA);
    GameplayCalibrator::OnNoteCut(isLeft,
                                  info.timeDeviation,
                                  info.cutDistanceToCenter,
                                  info.cutPoint,
                                  info.cutNormal,
                                  info.notePosition,
                                  info.worldRotation,
                                  info.inverseWorldRotation);
}

void InstallNoteCutHooks() {
    INSTALL_HOOK(PaperLogger, NoteController_SendNoteWasCutEvent);
}
