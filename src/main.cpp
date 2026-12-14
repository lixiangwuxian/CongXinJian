#include "main.hpp"

#include "config.hpp"
#include "custom-types/shared/register.hpp"
#include "gameplay_calibrator.hpp"
#include "i18n.hpp"
#include "native_offset_sync.hpp"
#include "offset_controller.hpp"
#include "scene_tracker.hpp"
#include "scotland2/shared/modloader.h"
#include "ui/mod_settings.hpp"
#include "ui/settings_tab.hpp"

void InstallVRControllerHooks();
void InstallNoteCutHooks();

static modloader::ModInfo modInfo{MOD_ID, VERSION, 0};
// Stores the ID and version of our mod, and is sent to
// the modloader upon startup

// Loads the config from disk using our modInfo, then returns it for use
// other config tools such as config-utils don't use this config, so it can be
// removed if those are in use
Configuration &getConfig() {
  static Configuration config(modInfo);
  return config;
}

// Called at the early stages of game loading
MOD_EXTERN_FUNC void setup(CModInfo *info) noexcept {
  *info = modInfo.to_c();

  // File logging
  Paper::Logger::RegisterFileContextId(PaperLogger.tag);

  // Load the JSON config now (no il2cpp calls), but defer the offset cache
  // refresh until late_load when il2cpp_functions::Init() has run -- otherwise
  // Quaternion::Euler / op_Multiply tries to look up Unity types too early.
  LoadTweakConfig();

  PaperLogger.info("Completed setup!");
}

// Called later on in the game loading - a good time to install function hooks
MOD_EXTERN_FUNC void late_load() noexcept {
  il2cpp_functions::Init();
  custom_types::Register::AutoRegister();

  // Derive Euler display angles from primary normalized quaternions on cold boot
  // so UI sliders always agree with loaded quaternions even if rotX/Y/Z were omitted.
  SyncEulerFromQuat(GetTweakConfig().left);
  SyncEulerFromQuat(GetTweakConfig().right);
  OffsetController::Refresh();

  PaperLogger.info("Installing hooks...");

  InstallVRControllerHooks();
  InstallNoteCutHooks();
  SceneTracker::InstallHooks();
  NativeOffsetSync::InstallHooks();

  PaperLogger.info("Installed all hooks!");

  SetLanguage(static_cast<Language>(GetTweakConfig().language));
  GameplayCalibrator::SyncScoreSubmission();
  RegisterSettingsTab();
  RegisterModSettings();
}