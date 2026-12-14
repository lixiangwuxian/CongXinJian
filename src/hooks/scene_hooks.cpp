#include "scene_tracker.hpp"

#include "config.hpp"
#include "gameplay_calibrator.hpp"
#include "gesture_controller.hpp"
#include "main.hpp"
#include "ui/settings_tab.hpp"

#include "GlobalNamespace/AudioClipAsyncLoader.hpp"
#include "GlobalNamespace/BeatmapDataLoader.hpp"
#include "GlobalNamespace/BeatmapKey.hpp"
#include "GlobalNamespace/BeatmapLevel.hpp"
#include "GlobalNamespace/BeatmapLevelsModel.hpp"
#include "GlobalNamespace/ColorScheme.hpp"
#include "GlobalNamespace/DisconnectedReason.hpp"
#include "GlobalNamespace/EnvironmentsListModel.hpp"
#include "GlobalNamespace/GameScenesManager.hpp"
#include "GlobalNamespace/GameplayModifiers.hpp"
#include "GlobalNamespace/IBeatmapLevelData.hpp"
#include "GlobalNamespace/LevelCompletionResults.hpp"
#include "GlobalNamespace/MissionCompletionResults.hpp"
#include "GlobalNamespace/MissionLevelScenesTransitionSetupDataSO.hpp"
#include "GlobalNamespace/MissionObjective.hpp"
#include "GlobalNamespace/MultiplayerLevelScenesTransitionSetupDataSO.hpp"
#include "GlobalNamespace/MultiplayerResultsData.hpp"
#include "GlobalNamespace/PlayerSpecificSettings.hpp"
#include "GlobalNamespace/ScenesTransitionSetupDataSO.hpp"
#include "GlobalNamespace/SettingsManager.hpp"
#include "GlobalNamespace/StandardLevelScenesTransitionSetupDataSO.hpp"
#include "GlobalNamespace/TutorialScenesTransitionSetupDataSO.hpp"

#include "System/Action.hpp"
#include "System/Action_1.hpp"
#include "System/Collections/IEnumerator.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Resources.hpp"
#include "UnityEngine/SceneManagement/LoadSceneMode.hpp"
#include "UnityEngine/SceneManagement/Scene.hpp"
#include "UnityEngine/SceneManagement/SceneManager.hpp"
#include "Zenject/DiContainer.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_set>

namespace {

using SteadyClock = std::chrono::steady_clock;

bool g_menuSceneLoaded = false;
bool g_sceneStateBootstrapped = false;
std::unordered_set<int32_t> g_loadedGameplaySceneHandles;
int32_t g_activeGameCoreHandle = 0;
bool g_inLevelTransition = false;
bool g_gameplaySessionActive = false;
bool g_currentSessionIsStandard = false;
bool g_pendingStandardRestart = false;
uint64_t g_gameplaySessionId = 0;
SteadyClock::time_point g_transitionEnterTime{};
SteadyClock::time_point g_pendingRestartTime{};
SteadyClock::time_point g_lastReconcileProbeTime{};
SafePtrUnity<GlobalNamespace::GameScenesManager> g_cachedScenesManager{};

// Scoped handshake between SLSTSD_Finish and GameScenesManager::ReplaceScenes to confirm
// that a Pause-menu Restart actually started a scene transition rather than being rejected
// early when GameScenesManager was already in transition or had no Finish subscriber.
bool g_inStandardRestartFinish = false;
GlobalNamespace::ScenesTransitionSetupDataSO* g_restartingStandardSetupData = nullptr;
bool g_restartTransitionAccepted = false;

constexpr float kOrphanTransitionGraceSec = 0.50f;
constexpr float kOrphanNoManagerFallbackSec = 5.0f;
constexpr float kPendingRestartGraceSec = 1.0f;
constexpr float kReconcileProbeIntervalSec = 0.25f;

bool IsGameplaySceneName(std::string const& name) {
    return name == "GameCore" ||
           name == "StandardGameplay" ||
           name == "MissionGameplay" ||
           name == "MultiplayerGameplay" ||
           name == "Tutorial";
}

GlobalNamespace::GameScenesManager* FindGameScenesManager() {
    if (g_cachedScenesManager.isAlive() &&
        UnityEngine::Object::op_Implicit_bool(g_cachedScenesManager.ptr())) {
        return g_cachedScenesManager.ptr();
    }
    g_cachedScenesManager.clear();
    try {
        auto arr = UnityEngine::Resources::FindObjectsOfTypeAll<GlobalNamespace::GameScenesManager*>();
        if (arr) {
            for (auto* gsm : arr) {
                if (gsm != nullptr && UnityEngine::Object::op_Implicit_bool(gsm)) {
                    g_cachedScenesManager = gsm;
                    return gsm;
                }
            }
        }
    } catch (...) {
    }
    return nullptr;
}

// Scan all currently loaded Unity scenes once so an early additive scene event
// cannot suppress discovering an already-loaded MainMenu or GameCore scene.
void BootstrapSceneStateOnce() {
    if (g_sceneStateBootstrapped) return;
    g_sceneStateBootstrapped = true;

    try {
        int count = UnityEngine::SceneManagement::SceneManager::get_sceneCount();
        for (int i = 0; i < count; ++i) {
            auto sc = UnityEngine::SceneManagement::SceneManager::GetSceneAt(i);
            if (!sc.IsValid() || !sc.get_isLoaded()) continue;
            std::string name(sc.get_name());
            if (name == "MainMenu") {
                g_menuSceneLoaded = true;
            } else if (IsGameplaySceneName(name)) {
                int32_t handle = sc.get_handle();
                g_loadedGameplaySceneHandles.insert(handle);
                if (name == "GameCore") {
                    g_activeGameCoreHandle = handle;
                }
            }
        }
    } catch (...) {
        // Fail-safe: leave g_menuSceneLoaded = false until SceneLoaded confirms MainMenu.
    }
}

void ExitGameplay(char const* source, uint64_t expectedSessionId = 0, bool initAborted = false) {
    if (expectedSessionId != 0 && expectedSessionId != g_gameplaySessionId) {
        return;
    }
    g_inLevelTransition = false;
    g_activeGameCoreHandle = 0;
    g_currentSessionIsStandard = false;
    if (g_gameplaySessionActive) {
        g_gameplaySessionActive = false;
        if (initAborted) {
            GameplayCalibrator::OnGameplayInitAborted();
        } else {
            GameplayCalibrator::OnGameplayEnd();
        }
        RefreshGameplayCalUI();
        PaperLogger.info("Scene: leaving gameplay #{} ({}, aborted={})", g_gameplaySessionId, source, initAborted);
    }
}

// RAII session-entry guard: wraps all mod-side enter/rollback logic in try/catch so NO C++
// exception escapes NO_CATCH hooks into IL2CPP, while still letting original managed IL2CPP
// exceptions unwind cleanly and roll back the aborted session.
struct GameplayInitGuard {
    uint64_t sessionId{0};
    bool committed{false};

    void EnterSafe(char const* source, bool allowLiveAutoCal) noexcept {
        try {
            GestureController::CancelActiveGrab("entering gameplay");
            FlushPendingConfigSave(/*force=*/true);

            g_pendingStandardRestart = false;

            if (g_gameplaySessionActive) {
                GameplayCalibrator::OnGameplayEnd();
                g_gameplaySessionActive = false;
                g_currentSessionIsStandard = false;
            }

            ++g_gameplaySessionId;
            sessionId = g_gameplaySessionId;
            g_activeGameCoreHandle = 0;  // Next GameCore SceneLoaded binds strictly to this session.
            g_inLevelTransition = true;
            g_transitionEnterTime = SteadyClock::now();
            g_gameplaySessionActive = true;
            g_currentSessionIsStandard = allowLiveAutoCal;

            GameplayCalibrator::OnGameplayStart(allowLiveAutoCal);
            PaperLogger.info("Scene: entering gameplay #{} ({}, allowLiveAutoCal={})",
                             sessionId, source, allowLiveAutoCal);
        } catch (...) {
            if (sessionId != 0) {
                try {
                    ExitGameplay("InitModExceptionRollback", sessionId, /*initAborted=*/true);
                } catch (...) {
                }
                sessionId = 0;
            }
        }
    }

    void Commit() noexcept { committed = true; }

    ~GameplayInitGuard() {
        if (!committed && sessionId != 0) {
            try {
                ExitGameplay("InitExceptionRollback", sessionId, /*initAborted=*/true);
            } catch (...) {
            }
        }
    }
};

// RAII session-exit guard for all *_Finish hooks (used with MAKE_HOOK_MATCH_NO_CATCH):
// cleans up gameplay state even when original Finish() throws a managed IL2CPP exception,
// without intercepting or aborting that managed exception.
struct FinishExitGuard {
    char const* source;
    uint64_t sid;
    bool trackStandardRestart{false};
    bool prevInRestartFinish{false};
    GlobalNamespace::ScenesTransitionSetupDataSO* prevRestartData{nullptr};
    bool prevRestartAccepted{false};
    bool returnedNormally{false};

    FinishExitGuard(char const* src, uint64_t sessionId,
                    GlobalNamespace::ScenesTransitionSetupDataSO* restartSetupData = nullptr,
                    bool trackRestart = false) noexcept
        : source(src), sid(sessionId), trackStandardRestart(trackRestart) {
        if (trackStandardRestart) {
            prevInRestartFinish = g_inStandardRestartFinish;
            prevRestartData = g_restartingStandardSetupData;
            prevRestartAccepted = g_restartTransitionAccepted;
            g_inStandardRestartFinish = true;
            g_restartingStandardSetupData = restartSetupData;
            g_restartTransitionAccepted = false;
        }
    }

    ~FinishExitGuard() {
        bool accepted = false;
        if (trackStandardRestart) {
            accepted = g_restartTransitionAccepted;
            g_inStandardRestartFinish = prevInRestartFinish;
            g_restartingStandardSetupData = prevRestartData;
            g_restartTransitionAccepted = prevRestartAccepted;
        }
        try {
            bool const stillOwnsSession = (sid != 0 && sid == g_gameplaySessionId);
            if (returnedNormally && trackStandardRestart && !accepted && !g_loadedGameplaySceneHandles.empty()) {
                // Restart was rejected (e.g. GameScenesManager already in transition) while the
                // gameplay scene remains alive: preserve the active Standard session intact.
                PaperLogger.warn(
                    "Scene: Standard Restart Finish returned without accepted ReplaceScenes transition "
                    "(preserving active session #{})", sid);
                return;
            }
            ExitGameplay(source, sid);
            if (returnedNormally && trackStandardRestart && stillOwnsSession && accepted) {
                g_pendingStandardRestart = true;
                g_pendingRestartTime = SteadyClock::now();
                PaperLogger.info("Scene: armed pending Standard restart (session #{}, ReplaceScenes accepted)", sid);
            } else if (returnedNormally && trackStandardRestart && !accepted) {
                PaperLogger.warn("Scene: Standard Restart Finish returned without accepted ReplaceScenes transition");
            }
        } catch (...) {
        }
    }
};

}  // namespace

namespace SceneTracker {

bool IsInMenu() {
    BootstrapSceneStateOnce();
    return g_menuSceneLoaded &&
           !g_inLevelTransition &&
           !g_pendingStandardRestart &&
           g_loadedGameplaySceneHandles.empty() &&
           !g_gameplaySessionActive;
}

bool IsInGameplay() {
    BootstrapSceneStateOnce();
    return g_gameplaySessionActive ||
           g_inLevelTransition ||
           g_pendingStandardRestart ||
           !g_loadedGameplaySceneHandles.empty();
}

void ReconcileIfStuckInMenu() {
    if (!g_inLevelTransition && !g_pendingStandardRestart) {
        return;
    }
    BootstrapSceneStateOnce();

    auto const now = SteadyClock::now();
    float const sinceProbe = std::chrono::duration<float>(now - g_lastReconcileProbeTime).count();
    if (sinceProbe >= 0.0f && sinceProbe < kReconcileProbeIntervalSec) {
        return;
    }
    g_lastReconcileProbeTime = now;

    // 1. Reconcile stale pending Standard restart even if an old gameplay scene stayed loaded
    //    (e.g., if an accepted ReplaceScenes aborted before loading a new GameCore).
    if (g_pendingStandardRestart) {
        float const elapsed = std::chrono::duration<float>(now - g_pendingRestartTime).count();
        if (elapsed >= kPendingRestartGraceSec) {
            auto* gsm = FindGameScenesManager();
            bool notTransitioning = false;
            if (gsm != nullptr) {
                try {
                    notTransitioning = !gsm->get_isInTransition();
                } catch (...) {
                    notTransitioning = false;
                }
            } else if (elapsed >= kOrphanNoManagerFallbackSec) {
                notTransitioning = true;
            }
            if (notTransitioning) {
                g_pendingStandardRestart = false;
                PaperLogger.warn(
                    "SceneTracker: cleared stale pending Standard restart after {:.2f}s (menuLoaded={}, gameplayScenes={})",
                    elapsed, g_menuSceneLoaded, g_loadedGameplaySceneHandles.size());
                if (g_menuSceneLoaded && !g_gameplaySessionActive &&
                    !g_inLevelTransition && g_loadedGameplaySceneHandles.empty()) {
                    GameplayCalibrator::OnReturnedToMenu();
                }
            }
        }
    }

    // 2. Reconcile orphaned gameplay Init transition when back in MainMenu with zero gameplay scenes.
    if (!g_inLevelTransition || !g_menuSceneLoaded ||
        !g_loadedGameplaySceneHandles.empty() || g_activeGameCoreHandle != 0) {
        return;
    }

    float const elapsed = std::chrono::duration<float>(now - g_transitionEnterTime).count();
    if (elapsed < kOrphanTransitionGraceSec) {
        return;
    }

    auto* gsm = FindGameScenesManager();
    bool notTransitioning = false;
    if (gsm != nullptr) {
        try {
            notTransitioning = !gsm->get_isInTransition();
        } catch (...) {
            notTransitioning = false;
        }
    } else if (elapsed >= kOrphanNoManagerFallbackSec) {
        notTransitioning = true;
    }
    if (notTransitioning) {
        PaperLogger.warn(
            "SceneTracker: recovering orphaned level transition #{} after {:.2f}s in MainMenu (gsm={})",
            g_gameplaySessionId, elapsed, gsm != nullptr);
        ExitGameplay("OrphanTransitionRecovery", g_gameplaySessionId, /*initAborted=*/true);
        if (g_menuSceneLoaded && !g_gameplaySessionActive &&
            !g_inLevelTransition && !g_pendingStandardRestart &&
            g_loadedGameplaySceneHandles.empty()) {
            GameplayCalibrator::OnReturnedToMenu();
        }
    }
}

}  // namespace SceneTracker

// ── GameScenesManager::ReplaceScenes acceptance verification (NO_CATCH) ──
MAKE_HOOK_MATCH_NO_CATCH(
    GameScenesManager_ReplaceScenes,
    &GlobalNamespace::GameScenesManager::ReplaceScenes,
    void,
    GlobalNamespace::GameScenesManager* self,
    GlobalNamespace::ScenesTransitionSetupDataSO* scenesTransitionSetupData,
    ArrayW<System::Collections::IEnumerator*> beforeNewScenesActivateRoutines,
    float minDuration,
    System::Action* afterMinDurationCallback,
    System::Action_1<Zenject::DiContainer*>* finishCallback) {
    bool wasInTransition = false;
    try {
        wasInTransition = (self != nullptr) && self->get_isInTransition();
    } catch (...) {
    }
    GameScenesManager_ReplaceScenes(
        self, scenesTransitionSetupData, beforeNewScenesActivateRoutines,
        minDuration, afterMinDurationCallback, finishCallback);
    try {
        bool nowInTransition = (self != nullptr) && self->get_isInTransition();
        if (!wasInTransition && nowInTransition &&
            g_inStandardRestartFinish &&
            scenesTransitionSetupData != nullptr &&
            scenesTransitionSetupData == g_restartingStandardSetupData) {
            g_restartTransitionAccepted = true;
        }
    } catch (...) {
    }
}

// ── Unity SceneManager load/unload authoritative tracking (NO_CATCH) ────
MAKE_HOOK_MATCH_NO_CATCH(
    SceneManager_Internal_SceneLoaded,
    &UnityEngine::SceneManagement::SceneManager::Internal_SceneLoaded,
    void,
    UnityEngine::SceneManagement::Scene scene,
    UnityEngine::SceneManagement::LoadSceneMode mode) {
    try {
        BootstrapSceneStateOnce();
        std::string name(scene.get_name());
        int32_t handle = scene.get_handle();
        if (name == "MainMenu") {
            g_menuSceneLoaded = true;
            g_pendingStandardRestart = false;
            if (!g_gameplaySessionActive && !g_inLevelTransition) {
                GameplayCalibrator::OnReturnedToMenu();
            }
        } else if (IsGameplaySceneName(name)) {
            g_loadedGameplaySceneHandles.insert(handle);
            if (name == "GameCore") {
                if (!g_gameplaySessionActive) {
                    // Preserve liveAutoCal ONLY for an accepted Standard Pause-menu Restart
                    // (MenuTransitionsHelper::ReplaceScenes skips Standard::InitAndSetupScenes);
                    // all other unexpected GameCore loads remain conservatively disabled.
                    bool const allowLive = g_pendingStandardRestart;
                    g_pendingStandardRestart = false;
                    GameplayInitGuard guard;
                    guard.EnterSafe(allowLive ? "SceneLoaded:GameCore(StandardRestart)"
                                              : "SceneLoaded:GameCore",
                                    allowLive);
                    guard.Commit();
                }
                g_inLevelTransition = false;
                g_activeGameCoreHandle = handle;
            }
        }
    } catch (...) {
    }
    SceneManager_Internal_SceneLoaded(scene, mode);
}

MAKE_HOOK_MATCH_NO_CATCH(
    SceneManager_Internal_SceneUnloaded,
    &UnityEngine::SceneManagement::SceneManager::Internal_SceneUnloaded,
    void,
    UnityEngine::SceneManagement::Scene scene) {
    try {
        BootstrapSceneStateOnce();
        std::string name(scene.get_name());
        int32_t handle = scene.get_handle();
        if (name == "MainMenu") {
            g_menuSceneLoaded = false;
        } else if (IsGameplaySceneName(name)) {
            g_loadedGameplaySceneHandles.erase(handle);
            // STRICT session ownership: ONLY terminate the active session when the unloaded
            // GameCore handle matches the handle bound to THIS session.
            if (name == "GameCore" && g_gameplaySessionActive &&
                g_activeGameCoreHandle != 0 && handle == g_activeGameCoreHandle) {
                ExitGameplay("SceneUnloaded:GameCore", g_gameplaySessionId);
            }
            if (g_menuSceneLoaded && !g_gameplaySessionActive &&
                !g_inLevelTransition && !g_pendingStandardRestart &&
                g_loadedGameplaySceneHandles.empty()) {
                GameplayCalibrator::OnReturnedToMenu();
            }
        }
    } catch (...) {
    }
    SceneManager_Internal_SceneUnloaded(scene);
}

// ── Standard (Solo / Practice / Party) — NO_CATCH preserves IL2CPP unwind ──
MAKE_HOOK_MATCH_NO_CATCH(
    SLSTSD_InitAndSetupScenes,
    &GlobalNamespace::StandardLevelScenesTransitionSetupDataSO::InitAndSetupScenes,
    void,
    GlobalNamespace::StandardLevelScenesTransitionSetupDataSO* self,
    GlobalNamespace::PlayerSpecificSettings* settings,
    StringW backButtonText,
    bool startPaused) {
    GameplayInitGuard guard;
    guard.EnterSafe("Standard::InitAndSetupScenes", /*allowLiveAutoCal=*/true);
    SLSTSD_InitAndSetupScenes(self, settings, backButtonText, startPaused);
    guard.Commit();
}

MAKE_HOOK_MATCH_NO_CATCH(
    SLSTSD_Finish,
    static_cast<void (GlobalNamespace::StandardLevelScenesTransitionSetupDataSO::*)(
        GlobalNamespace::LevelCompletionResults*)>(
        &GlobalNamespace::StandardLevelScenesTransitionSetupDataSO::Finish),
    void,
    GlobalNamespace::StandardLevelScenesTransitionSetupDataSO* self,
    GlobalNamespace::LevelCompletionResults* results) {
    uint64_t sid = 0;
    bool isStandardRestart = false;
    try {
        sid = g_gameplaySessionId;
        isStandardRestart =
            g_currentSessionIsStandard &&
            results != nullptr &&
            results->levelEndAction == GlobalNamespace::LevelCompletionResults_LevelEndAction::Restart;
    } catch (...) {
    }
    FinishExitGuard guard{"Standard::Finish", sid, self, isStandardRestart};
    SLSTSD_Finish(self, results);
    guard.returnedNormally = true;
}

// ── Campaign (Mission) ──────────────────────────────────────────────────
MAKE_HOOK_MATCH_NO_CATCH(
    MLSTSD_Init_Model,
    static_cast<void (GlobalNamespace::MissionLevelScenesTransitionSetupDataSO::*)(
        StringW, ByRef<GlobalNamespace::BeatmapKey>, GlobalNamespace::BeatmapLevel*,
        ArrayW<GlobalNamespace::MissionObjective*>, GlobalNamespace::ColorScheme*,
        GlobalNamespace::GameplayModifiers*, GlobalNamespace::PlayerSpecificSettings*,
        GlobalNamespace::EnvironmentsListModel*, GlobalNamespace::BeatmapLevelsModel*,
        GlobalNamespace::AudioClipAsyncLoader*, GlobalNamespace::SettingsManager*,
        GlobalNamespace::BeatmapDataLoader*, StringW)>(
        &GlobalNamespace::MissionLevelScenesTransitionSetupDataSO::Init),
    void,
    GlobalNamespace::MissionLevelScenesTransitionSetupDataSO* self,
    StringW missionId,
    ByRef<GlobalNamespace::BeatmapKey> beatmapKey,
    GlobalNamespace::BeatmapLevel* beatmapLevel,
    ArrayW<GlobalNamespace::MissionObjective*> missionObjectives,
    GlobalNamespace::ColorScheme* overrideColorScheme,
    GlobalNamespace::GameplayModifiers* gameplayModifiers,
    GlobalNamespace::PlayerSpecificSettings* playerSpecificSettings,
    GlobalNamespace::EnvironmentsListModel* environmentsListModel,
    GlobalNamespace::BeatmapLevelsModel* beatmapLevelsModel,
    GlobalNamespace::AudioClipAsyncLoader* audioClipAsyncLoader,
    GlobalNamespace::SettingsManager* settingsManager,
    GlobalNamespace::BeatmapDataLoader* beatmapDataLoader,
    StringW backButtonText) {
    GameplayInitGuard guard;
    guard.EnterSafe("Mission::Init(Model)", /*allowLiveAutoCal=*/false);
    MLSTSD_Init_Model(self, missionId, beatmapKey, beatmapLevel, missionObjectives,
                      overrideColorScheme, gameplayModifiers, playerSpecificSettings,
                      environmentsListModel, beatmapLevelsModel, audioClipAsyncLoader,
                      settingsManager, beatmapDataLoader, backButtonText);
    guard.Commit();
}

MAKE_HOOK_MATCH_NO_CATCH(
    MLSTSD_Init_LevelData,
    static_cast<void (GlobalNamespace::MissionLevelScenesTransitionSetupDataSO::*)(
        StringW, GlobalNamespace::IBeatmapLevelData*, ByRef<GlobalNamespace::BeatmapKey>,
        GlobalNamespace::BeatmapLevel*, ArrayW<GlobalNamespace::MissionObjective*>,
        GlobalNamespace::ColorScheme*, GlobalNamespace::GameplayModifiers*,
        GlobalNamespace::PlayerSpecificSettings*, GlobalNamespace::EnvironmentsListModel*,
        GlobalNamespace::AudioClipAsyncLoader*, GlobalNamespace::SettingsManager*,
        GlobalNamespace::BeatmapDataLoader*, StringW)>(
        &GlobalNamespace::MissionLevelScenesTransitionSetupDataSO::Init),
    void,
    GlobalNamespace::MissionLevelScenesTransitionSetupDataSO* self,
    StringW missionId,
    GlobalNamespace::IBeatmapLevelData* beatmapLevelData,
    ByRef<GlobalNamespace::BeatmapKey> beatmapKey,
    GlobalNamespace::BeatmapLevel* beatmapLevel,
    ArrayW<GlobalNamespace::MissionObjective*> missionObjectives,
    GlobalNamespace::ColorScheme* overrideColorScheme,
    GlobalNamespace::GameplayModifiers* gameplayModifiers,
    GlobalNamespace::PlayerSpecificSettings* playerSpecificSettings,
    GlobalNamespace::EnvironmentsListModel* environmentsListModel,
    GlobalNamespace::AudioClipAsyncLoader* audioClipAsyncLoader,
    GlobalNamespace::SettingsManager* settingsManager,
    GlobalNamespace::BeatmapDataLoader* beatmapDataLoader,
    StringW backButtonText) {
    GameplayInitGuard guard;
    guard.EnterSafe("Mission::Init(LevelData)", /*allowLiveAutoCal=*/false);
    MLSTSD_Init_LevelData(self, missionId, beatmapLevelData, beatmapKey, beatmapLevel,
                          missionObjectives, overrideColorScheme, gameplayModifiers,
                          playerSpecificSettings, environmentsListModel, audioClipAsyncLoader,
                          settingsManager, beatmapDataLoader, backButtonText);
    guard.Commit();
}

MAKE_HOOK_MATCH_NO_CATCH(
    MLSTSD_Finish,
    &GlobalNamespace::MissionLevelScenesTransitionSetupDataSO::Finish,
    void,
    GlobalNamespace::MissionLevelScenesTransitionSetupDataSO* self,
    GlobalNamespace::MissionCompletionResults* results) {
    FinishExitGuard guard{"Mission::Finish", g_gameplaySessionId};
    MLSTSD_Finish(self, results);
    guard.returnedNormally = true;
}

// ── Multiplayer ─────────────────────────────────────────────────────────
MAKE_HOOK_MATCH_NO_CATCH(
    MPLSTSD_InitAndSetupScenes,
    &GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO::InitAndSetupScenes,
    void,
    GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO* self) {
    GameplayInitGuard guard;
    guard.EnterSafe("Multiplayer::InitAndSetupScenes", /*allowLiveAutoCal=*/false);
    MPLSTSD_InitAndSetupScenes(self);
    guard.Commit();
}

MAKE_HOOK_MATCH_NO_CATCH(
    MPLSTSD_Finish,
    &GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO::Finish,
    void,
    GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO* self,
    GlobalNamespace::MultiplayerResultsData* resultsData) {
    FinishExitGuard guard{"Multiplayer::Finish", g_gameplaySessionId};
    MPLSTSD_Finish(self, resultsData);
    guard.returnedNormally = true;
}

MAKE_HOOK_MATCH_NO_CATCH(
    MPLSTSD_FinishWithDisconnect,
    &GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO::FinishWithDisconnect,
    void,
    GlobalNamespace::MultiplayerLevelScenesTransitionSetupDataSO* self,
    GlobalNamespace::DisconnectedReason disconnectedReason) {
    FinishExitGuard guard{"Multiplayer::FinishWithDisconnect", g_gameplaySessionId};
    MPLSTSD_FinishWithDisconnect(self, disconnectedReason);
    guard.returnedNormally = true;
}

// ── Tutorial ────────────────────────────────────────────────────────────
MAKE_HOOK_MATCH_NO_CATCH(
    TSTSD_Init,
    &GlobalNamespace::TutorialScenesTransitionSetupDataSO::Init,
    void,
    GlobalNamespace::TutorialScenesTransitionSetupDataSO* self,
    GlobalNamespace::PlayerSpecificSettings* playerSpecificSettings) {
    GameplayInitGuard guard;
    guard.EnterSafe("Tutorial::Init", /*allowLiveAutoCal=*/false);
    TSTSD_Init(self, playerSpecificSettings);
    guard.Commit();
}

MAKE_HOOK_MATCH_NO_CATCH(
    TSTSD_Finish,
    &GlobalNamespace::TutorialScenesTransitionSetupDataSO::Finish,
    void,
    GlobalNamespace::TutorialScenesTransitionSetupDataSO* self,
    GlobalNamespace::TutorialScenesTransitionSetupDataSO_TutorialEndStateType endState) {
    FinishExitGuard guard{"Tutorial::Finish", g_gameplaySessionId};
    TSTSD_Finish(self, endState);
    guard.returnedNormally = true;
}

namespace SceneTracker {
void InstallHooks() {
    INSTALL_HOOK(PaperLogger, GameScenesManager_ReplaceScenes);
    INSTALL_HOOK(PaperLogger, SceneManager_Internal_SceneLoaded);
    INSTALL_HOOK(PaperLogger, SceneManager_Internal_SceneUnloaded);
    INSTALL_HOOK(PaperLogger, SLSTSD_InitAndSetupScenes);
    INSTALL_HOOK(PaperLogger, SLSTSD_Finish);
    INSTALL_HOOK(PaperLogger, MLSTSD_Init_Model);
    INSTALL_HOOK(PaperLogger, MLSTSD_Init_LevelData);
    INSTALL_HOOK(PaperLogger, MLSTSD_Finish);
    INSTALL_HOOK(PaperLogger, MPLSTSD_InitAndSetupScenes);
    INSTALL_HOOK(PaperLogger, MPLSTSD_Finish);
    INSTALL_HOOK(PaperLogger, MPLSTSD_FinishWithDisconnect);
    INSTALL_HOOK(PaperLogger, TSTSD_Init);
    INSTALL_HOOK(PaperLogger, TSTSD_Finish);
}
}
