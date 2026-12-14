#include "ui/settings_tab.hpp"

#include "config.hpp"
#include "gameplay_calibrator.hpp"
#include "gesture_controller.hpp"
#include "i18n.hpp"
#include "main.hpp"
#include "native_offset_sync.hpp"
#include "offset_controller.hpp"

#include "bsml/shared/BSML-Lite/Creation/Buttons.hpp"
#include "bsml/shared/BSML-Lite/Creation/Layout.hpp"
#include "bsml/shared/BSML-Lite/Creation/Settings.hpp"
#include "bsml/shared/BSML-Lite/Creation/Text.hpp"
#include "bsml/shared/BSML/Components/ExternalComponents.hpp"
#include "bsml/shared/BSML/Components/ScrollView.hpp"
#include "bsml/shared/BSML/Components/ScrollViewContent.hpp"
#include "bsml/shared/BSML/Components/Settings/DropdownListSetting.hpp"
#include "bsml/shared/BSML/Components/Settings/SliderSetting.hpp"
#include "bsml/shared/BSML/Components/Settings/ToggleSetting.hpp"
#include "bsml/shared/BSML/GameplaySetup/GameplaySetup.hpp"
#include "bsml/shared/BSML/GameplaySetup/GameplaySetupMenu.hpp"
#include "bsml/shared/BSML/GameplaySetup/MenuType.hpp"

#include "TMPro/TextMeshProUGUI.hpp"

#include "UnityEngine/Color.hpp"
#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Rect.hpp"
#include "UnityEngine/RectOffset.hpp"
#include "UnityEngine/RectTransform.hpp"
#include "UnityEngine/TextAnchor.hpp"
#include "UnityEngine/Transform.hpp"
#include "UnityEngine/UI/Button.hpp"
#include "UnityEngine/UI/ColorBlock.hpp"
#include "UnityEngine/UI/ContentSizeFitter.hpp"
#include "UnityEngine/UI/Image.hpp"
#include "UnityEngine/UI/LayoutElement.hpp"
#include "UnityEngine/UI/LayoutRebuilder.hpp"
#include "UnityEngine/UI/Selectable.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>

namespace {

// ── Limits ──────────────────────────────────────────────────────────────
// Sliders display in cm; config stores in m (÷100), sharing kMaxOffsetCm/Meters
constexpr float kPosMin = -kMaxOffsetCm, kPosMax = kMaxOffsetCm, kPosStep = 0.1f;
constexpr float kRotMin = -180.0f, kRotMax = 180.0f, kRotStep = 0.1f;

// Stable BSML GameplaySetupMenu registration identity key (NEVER mutated on language switch
// so BSML's config.hiddenTabs persistence remains consistent across Chinese/English).
constexpr char const* kStableGameplaySetupTabKey = "CongXinJian";

// ── Layout metrics (GameplaySetup mod-tab viewport is ~100-110u wide × 60u tall) ──
constexpr float kContentW  = 92.0f;  // Leaves clear margin on right for ScrollView scrollbar
constexpr float kColGap    = 2.0f;
constexpr float kHalfW     = (kContentW - kColGap) * 0.5f;  // 45.0f
constexpr float kDropRowH  = 7.0f;
constexpr float kBtnRowH   = 6.6f;
constexpr float kHeaderH   = 3.8f;
constexpr float kSliderH   = 5.8f;
constexpr float kSliderGap = 0.6f;
constexpr float k6DofH     = kHeaderH + 3.0f * kSliderH + 3.0f * kSliderGap;  // 23.0f
constexpr float kZSliderH  = 6.2f;
constexpr float kToggleH   = 6.6f;

// ── Dropdown choice lists (populated from I18n() at build time) ────────
std::array<std::string_view, 7> kModeNames{};
constexpr std::array<AdjustmentMode, 7> kModeValues = {
    AdjustmentMode::None, AdjustmentMode::Position, AdjustmentMode::Rotation,
    AdjustmentMode::PosAndRot, AdjustmentMode::SwingBenchmark,
    AdjustmentMode::PositionAuto, AdjustmentMode::RotationAuto
};

std::array<std::string_view, 5> kButtonNames{};
constexpr std::array<ControllerButton, 5> kButtonValues = {
    ControllerButton::ThumbstickPress,
    ControllerButton::Trigger, ControllerButton::Grip,
    ControllerButton::PrimaryButton, ControllerButton::SecondaryButton
};

std::array<std::string, kSlotCount> g_slotNameStorage{};
std::array<std::string_view, kSlotCount> kSlotNames{};

std::string FormatSlotName(std::string_view fmt, int n) {
    std::string out(fmt);
    auto pos = out.find("%s");
    if (pos != std::string::npos) {
        out.replace(pos, 2, std::to_string(n));
    }
    return out;
}

int ModeToIndex(AdjustmentMode m) {
    for (int i = 0; i < (int)kModeValues.size(); ++i)
        if (kModeValues[i] == m) return i;
    return 0;
}

int ButtonToIndex(ControllerButton b) {
    for (int i = 0; i < (int)kButtonValues.size(); ++i)
        if (kButtonValues[i] == b) return i;
    return 0;
}

void SyncDropdownStrings() {
    auto& s = I18n();
    kModeNames = {s.modeDisabled, s.modeManualPos, s.modeManualRot, s.modeManual6DOF,
                  s.modeSwingBenchmark, s.modeAutoPos, s.modeAutoRot};
    kButtonNames = {s.btnThumbstick, s.btnTrigger, s.btnGrip, s.btnPrimary, s.btnSecondary};
    for (int i = 0; i < kSlotCount; ++i) {
        g_slotNameStorage[i] = FormatSlotName(s.slotNameFmt, i + 1);
        kSlotNames[i] = g_slotNameStorage[i];
    }
}

enum class CalNotice {
    None,
    LocalSaveFailed,
    LocalSaveReadOnly,
    SlotSaveFailed,
    NativeImportOk,
    NativeImportSaveFailed,
    NativeImportUntrusted,
    NativeImportOutOfRange,
    NativeImportSettingsOpen,
    NativeImportBusy,
    NativeImportFailed,
    NativeExportSaving,
    NativeExportDone,
    NativeExportUntrusted,
    NativeExportSettingsOpen,
    NativeExportBusy,
    NativeExportSaveFailed,
    NativeExportFailed
};

// ── State (all cross-frame Unity/IL2CPP references are GC-rooted) ───────
SafePtr<BSML::GameplaySetupMenu> g_gameplaySetupMenu{};
SafePtrUnity<UnityEngine::GameObject> g_tabContainer{};
SafePtrUnity<BSML::ScrollViewContent> g_scrollViewContent{};
int g_selectedHand = 0;  // 0=left, 1=right
std::array<SafePtrUnity<BSML::SliderSetting>, 7> g_increments{};
SafePtrUnity<UnityEngine::UI::Button> g_leftBtn{};
SafePtrUnity<UnityEngine::UI::Button> g_rightBtn{};
SafePtrUnity<BSML::DropdownListSetting> g_modeDropdown{};
SafePtrUnity<BSML::DropdownListSetting> g_buttonDropdown{};
SafePtrUnity<BSML::DropdownListSetting> g_slotDropdown{};
SafePtrUnity<UnityEngine::UI::Button> g_mirrorBtn{};
SafePtrUnity<UnityEngine::UI::Button> g_importBtn{};
SafePtrUnity<UnityEngine::UI::Button> g_exportBtn{};
SafePtrUnity<TMPro::TextMeshProUGUI> g_calStatusText{};
SafePtrUnity<TMPro::TextMeshProUGUI> g_noticeText{};

CalNotice g_calNotice = CalNotice::None;
int g_calNoticeProfileNum = 0;
int g_calNoticeSourceSlot = 0;
bool g_calNoticeSwitched = false;
bool g_calNoticeOverLimit = false;
bool g_syncingUI = false;
bool g_suppressDropdownCallbacks = false;
bool g_uiNeedsRefresh = false;
bool g_needsTabRebuild = false;
bool g_pendingSlotDropdownResync = false;
bool g_lastObservedSaveFailed = false;

template <typename T>
bool UnityAlive(SafePtrUnity<T> const& obj) {
    return obj.isAlive() && UnityEngine::Object::op_Implicit_bool(obj.ptr());
}

template <typename T>
bool RawUnityAlive(T* obj) {
    return obj != nullptr && UnityEngine::Object::op_Implicit_bool(obj);
}

void ClearWidgetRefs() {
    g_scrollViewContent.clear();
    for (auto& s : g_increments) s.clear();
    g_leftBtn.clear();
    g_rightBtn.clear();
    g_modeDropdown.clear();
    g_buttonDropdown.clear();
    g_slotDropdown.clear();
    g_mirrorBtn.clear();
    g_importBtn.clear();
    g_exportBtn.clear();
    g_calStatusText.clear();
    g_noticeText.clear();
}

void DestroyTabChildren(UnityEngine::GameObject* containerPtr) {
    if (!RawUnityAlive(containerPtr)) return;
    auto parent = containerPtr->get_transform();
    int count = parent->get_childCount();
    for (int i = count - 1; i >= 0; --i) {
        auto child = parent->GetChild(i);
        if (child) {
            auto go = child->get_gameObject();
            if (RawUnityAlive(go.ptr())) {
                go->SetActive(false);
                UnityEngine::Object::Destroy(go.ptr());
            }
        }
    }
}

// Passively update the display-only tabName backing field WITHOUT calling Tab::set_tabName()
// (which would synchronously call TabSelector::Refresh() -> TabSelected(nullptr, 0), forcibly
// switching away from our tab during activation) and WITHOUT mutating menu->name (which is BSML's
// persistent config.hiddenTabs key). BSML picks up the updated tabName cleanly on next GameplaySetup activation.
void SyncPassiveTabDisplayName() {
    if (!g_gameplaySetupMenu) return;
    auto* menu = g_gameplaySetupMenu.ptr();
    if (RawUnityAlive(menu->tab)) {
        StringW desired(I18n().tabTitle);
        if (!menu->tab->tabName || static_cast<std::string>(menu->tab->tabName) != I18n().tabTitle) {
            menu->tab->tabName = desired;
        }
    }
}

// ── Layout & dropdown helpers ───────────────────────────────────────────

UnityEngine::UI::LayoutElement* GetOrAddLayoutElement(UnityEngine::GameObject* go) {
    if (!RawUnityAlive(go)) return nullptr;
    auto* le = go->GetComponent<UnityEngine::UI::LayoutElement*>();
    if (!RawUnityAlive(le)) {
        le = go->AddComponent<UnityEngine::UI::LayoutElement*>();
    }
    return le;
}

void SetLayoutSize(UnityEngine::GameObject* go, float prefW, float prefH) {
    auto* le = GetOrAddLayoutElement(go);
    if (!RawUnityAlive(le)) return;
    if (prefW >= 0.0f) {
        le->set_minWidth(prefW);
        le->set_preferredWidth(prefW);
    }
    if (prefH >= 0.0f) {
        le->set_minHeight(prefH);
        le->set_preferredHeight(prefH);
    }
}

void UnconstrainFitter(UnityEngine::GameObject* go) {
    if (!RawUnityAlive(go)) return;
    auto* csf = go->GetComponent<UnityEngine::UI::ContentSizeFitter*>();
    if (RawUnityAlive(csf)) {
        csf->set_horizontalFit(UnityEngine::UI::ContentSizeFitter::FitMode::Unconstrained);
        csf->set_verticalFit(UnityEngine::UI::ContentSizeFitter::FitMode::Unconstrained);
    }
}

void ConfigureRow(UnityEngine::UI::HorizontalLayoutGroup* row,
                  float width, float height, float spacing = kColGap) {
    if (!RawUnityAlive(row)) return;
    UnconstrainFitter(row->get_gameObject());
    row->set_spacing(spacing);
    row->set_childAlignment(UnityEngine::TextAnchor::MiddleCenter);
    row->set_childControlWidth(true);
    row->set_childForceExpandWidth(false);
    row->set_childControlHeight(true);
    row->set_childForceExpandHeight(false);
    SetLayoutSize(row->get_gameObject(), width, height);
}

void ConfigureCell(UnityEngine::UI::VerticalLayoutGroup* cell,
                   float width, float height, bool controlChildren = true) {
    if (!RawUnityAlive(cell)) return;
    UnconstrainFitter(cell->get_gameObject());
    cell->set_childAlignment(UnityEngine::TextAnchor::MiddleCenter);
    cell->set_childControlWidth(controlChildren);
    cell->set_childForceExpandWidth(controlChildren);
    cell->set_childControlHeight(controlChildren);
    cell->set_childForceExpandHeight(controlChildren);
    SetLayoutSize(cell->get_gameObject(), width, height);
}

void ConfigureButton(UnityEngine::UI::Button* btn, float width, float height, float fontSize = 3.4f) {
    if (!RawUnityAlive(btn)) return;
    UnconstrainFitter(btn->get_gameObject());
    SetLayoutSize(btn->get_gameObject(), width, height);
    BSML::Lite::SetButtonTextSize(btn, fontSize);
    BSML::Lite::ToggleButtonWordWrapping(btn, false);
    auto* tmp = btn->GetComponentInChildren<TMPro::TextMeshProUGUI*>(true);
    if (RawUnityAlive(tmp)) {
        tmp->set_enableAutoSizing(true);
        tmp->set_fontSizeMin(2.3f);
        tmp->set_fontSizeMax(fontSize);
        tmp->set_overflowMode(TMPro::TextOverflowModes::Ellipsis);
    }
}

void ConfigureDropdownCell(BSML::DropdownListSetting* dd, float width, float height) {
    if (!RawUnityAlive(dd)) return;
    auto ddParent = dd->get_transform()->get_parent();
    if (RawUnityAlive(ddParent.ptr())) {
        SetLayoutSize(ddParent->get_gameObject(), width, height);

        // Explicitly partition the narrowed 45u BSMLDropdownList between Label (36%)
        // and Dropdown (64%) so neither Chinese nor English labels overlap or clip.
        auto labelTr = ddParent->Find("Label");
        if (RawUnityAlive(labelTr.ptr())) {
            auto labelRect = labelTr.try_cast<UnityEngine::RectTransform>().value_or(nullptr);
            if (RawUnityAlive(labelRect.ptr())) {
                labelRect->set_anchorMin({0.0f, 0.0f});
                labelRect->set_anchorMax({0.36f, 1.0f});
                labelRect->set_offsetMin({0.0f, 0.0f});
                labelRect->set_offsetMax({-0.8f, 0.0f});
            }
            auto* labelTmp = labelTr->GetComponent<TMPro::TextMeshProUGUI*>();
            if (RawUnityAlive(labelTmp)) {
                labelTmp->set_fontSize(3.2f);
                labelTmp->set_enableAutoSizing(true);
                labelTmp->set_fontSizeMin(2.2f);
                labelTmp->set_fontSizeMax(3.3f);
                labelTmp->set_enableWordWrapping(false);
                labelTmp->set_overflowMode(TMPro::TextOverflowModes::Ellipsis);
            }
        }
    }

    auto ddRect = dd->get_transform().try_cast<UnityEngine::RectTransform>().value_or(nullptr);
    if (RawUnityAlive(ddRect.ptr())) {
        ddRect->set_anchorMin({0.36f, 0.0f});
        ddRect->set_anchorMax({1.0f, 1.0f});
        ddRect->set_offsetMin({0.8f, 0.0f});
        ddRect->set_offsetMax({0.0f, 0.0f});
    }

    if (RawUnityAlive(dd->dropdown) && RawUnityAlive(dd->dropdown->_text.ptr())) {
        auto* txt = dd->dropdown->_text.ptr();
        txt->set_fontSize(3.1f);
        txt->set_enableAutoSizing(true);
        txt->set_fontSizeMin(2.1f);
        txt->set_fontSizeMax(3.2f);
        txt->set_enableWordWrapping(false);
        txt->set_overflowMode(TMPro::TextOverflowModes::Ellipsis);
    }
}

// Programmatically set a BSML::DropdownListSetting's selected index without firing callbacks.
// Needed because BSML 0.4.55's CreateDropdown compares UTF-8 std::string_view against UTF-16
// StringW using beatsaber-hook's byte-vs-char16 strcomp, which fails on all non-ASCII/Chinese
// labels and silently resets every Chinese dropdown to index 0 (Slot 1 / Disabled / Thumbstick).
void SetDropdownIndex(BSML::DropdownListSetting* dd, int idx) {
    if (!RawUnityAlive(dd)) return;
    int count = dd->values ? static_cast<int>(dd->values.size()) : 0;
    if (count <= 0) return;
    idx = std::clamp(idx, 0, count - 1);

    struct SuppressGuard {
        bool& flag;
        bool prev;
        explicit SuppressGuard(bool& f) : flag(f), prev(f) { flag = true; }
        ~SuppressGuard() { flag = prev; }
    } guard{g_suppressDropdownCallbacks};

    dd->index = idx;
    if (RawUnityAlive(dd->dropdown)) {
        dd->dropdown->SelectCellWithIdx(idx);
    }
    dd->UpdateState();
}

void SyncDropdownsFromConfig() {
    auto const& cfg = GetTweakConfig();
    if (UnityAlive(g_modeDropdown)) {
        SetDropdownIndex(g_modeDropdown.ptr(), ModeToIndex(cfg.adjustmentMode));
    }
    if (UnityAlive(g_buttonDropdown)) {
        SetDropdownIndex(g_buttonDropdown.ptr(), ButtonToIndex(cfg.assignedButton));
    }
    if (UnityAlive(g_slotDropdown)) {
        int slotIdx = std::clamp(cfg.activeSlot - 1, 0, kSlotCount - 1);
        SetDropdownIndex(g_slotDropdown.ptr(), slotIdx);
    }
}

bool EnsureTabAlive() {
    if (!UnityAlive(g_tabContainer)) {
        g_tabContainer.clear();
        ClearWidgetRefs();
        return false;
    }
    return true;
}

void UpdateGameplayCalDisplay();

void UpdateSyncButtonsInteractable() {
    bool const interactable = !NativeOffsetSync::IsExportInFlight();
    if (UnityAlive(g_importBtn)) {
        g_importBtn.ptr()->set_interactable(interactable);
    }
    if (UnityAlive(g_exportBtn)) {
        g_exportBtn.ptr()->set_interactable(interactable);
    }
}

// For non-offset global UI preferences (gesture mode, grab button, live toggle) that must NOT
// invalidate calibration samples and must NOT persist uncommitted gesture offset previews.
bool SaveSettingsOnly() {
    bool ok = SaveGlobalConfigOnly();
    if (ok) {
        if (g_calNotice == CalNotice::LocalSaveFailed || g_calNotice == CalNotice::LocalSaveReadOnly) {
            g_calNotice = CalNotice::None;
        }
    } else {
        g_calNotice = IsGlobalConfigTrusted() ? CalNotice::LocalSaveFailed : CalNotice::LocalSaveReadOnly;
        PaperLogger.error("UI: SaveGlobalConfigOnly failed (globalTrusted={})", IsGlobalConfigTrusted());
    }
    return ok;
}

// For discrete saber offset/enable buttons (toggle, reset, mirror) that persist immediately.
// Callers MUST cancel any active gesture grab BEFORE mutating config fields.
void CommitAndRefresh() {
    OffsetController::Refresh();
    bool saved = SaveTweakConfig();
    GameplayCalibrator::NotifyOffsetsChanged();
    if (saved) {
        g_calNotice = CalNotice::None;
    } else {
        g_calNotice = IsActiveSlotTrusted() ? CalNotice::LocalSaveFailed : CalNotice::LocalSaveReadOnly;
    }
    UpdateGameplayCalDisplay();
}

// For continuous slider drags: apply immediately in-memory, debounce disk writes to avoid
// redundant JSON writes on every drag frame while still flushing on grab start / slot switch / play.
// Callers MUST cancel any active gesture grab BEFORE mutating config fields.
void CommitSliderAndRefresh() {
    OffsetController::Refresh();
    ScheduleDebouncedSave();
    GameplayCalibrator::NotifyOffsetsChanged();
    g_calNotice = IsActiveSlotTrusted() ? CalNotice::None : CalNotice::LocalSaveReadOnly;
    UpdateGameplayCalDisplay();
}

std::string FormatCalNotice(CalNotice notice, bool zh) {
    char tmp[192] = "";
    switch (notice) {
    case CalNotice::LocalSaveFailed:
        return zh ? "<color=#FFAA44>⚠已应用·本地保存失败(将自动重试)</color>"
                  : "<color=#FFAA44>⚠Applied·Local Save Failed (Retrying)</color>";
    case CalNotice::LocalSaveReadOnly:
        return zh ? "<color=#FFAA44>⚠仅内存生效·配置只读保护未写入磁盘</color>"
                  : "<color=#FFAA44>⚠In-Memory Only·Read-Only Protection</color>";
    case CalNotice::SlotSaveFailed:
        return zh ? "<color=#FF5555>✖切槽失败·已保留原槽位</color>"
                  : "<color=#FF5555>✖Slot Switch Failed·Kept Current</color>";
    case CalNotice::NativeImportOk:
        if (g_calNoticeProfileNum > 0) {
            std::snprintf(tmp, sizeof(tmp),
                          zh ? "<color=#66FF88>✔已导入原生(自定义%d)</color>"
                             : "<color=#66FF88>✔Imported Native (Custom %d)</color>",
                          g_calNoticeProfileNum);
            return tmp;
        }
        return zh ? "<color=#66FF88>✔已导入原生(默认)</color>"
                  : "<color=#66FF88>✔Imported Native (Default)</color>";
    case CalNotice::NativeImportSaveFailed:
        if (g_calNoticeProfileNum > 0) {
            std::snprintf(tmp, sizeof(tmp),
                          zh ? "<color=#FFAA44>⚠已导入原生(自定义%d)·本地保存失败将重试</color>"
                             : "<color=#FFAA44>⚠Imported Native (C%d)·Save Failed (Retrying)</color>",
                          g_calNoticeProfileNum);
            return tmp;
        }
        return zh ? "<color=#FFAA44>⚠已导入原生(默认)·本地保存失败将重试</color>"
                  : "<color=#FFAA44>⚠Imported Native (Default)·Save Failed (Retrying)</color>";
    case CalNotice::NativeImportUntrusted:
        return zh ? "<color=#FF5555>✖导入失败·当前槽位未就绪</color>"
                  : "<color=#FF5555>✖Import Failed·Slot Untrusted</color>";
    case CalNotice::NativeImportOutOfRange:
        return zh ? "<color=#FF5555>✖导入失败·原生偏移超出±50cm范围</color>"
                  : "<color=#FF5555>✖Import Failed·Exceeds ±50cm Range</color>";
    case CalNotice::NativeImportSettingsOpen:
        return zh ? "<color=#FFAA44>✖请先关闭游戏原生设置界面</color>"
                  : "<color=#FFAA44>✖Close Beat Saber Settings First</color>";
    case CalNotice::NativeImportBusy:
        return zh ? "<color=#FFAA44>⏳原生配置正在读写·请稍后重试</color>"
                  : "<color=#FFAA44>⏳Native Profile Busy·Try Again</color>";
    case CalNotice::NativeImportFailed:
        return zh ? "<color=#FF5555>✖导入失败·原生配置未就绪</color>"
                  : "<color=#FF5555>✖Import Failed·Native Not Ready</color>";
    case CalNotice::NativeExportSaving:
        std::snprintf(tmp, sizeof(tmp),
                      zh ? "<color=#FFDD66>⏳正在保存槽位%d至原生(自定义%d)...</color>"
                         : "<color=#FFDD66>⏳Saving Slot %d → Native (Custom %d)...</color>",
                      g_calNoticeSourceSlot, g_calNoticeProfileNum);
        return tmp;
    case CalNotice::NativeExportDone:
        if (g_calNoticeSwitched && g_calNoticeOverLimit) {
            std::snprintf(tmp, sizeof(tmp),
                          zh ? "<color=#FFDD66>⚠槽位%d已切至原生自定义%d并保存·超±10cm(原生滑块编辑会截断)</color>"
                             : "<color=#FFDD66>⚠Slot %d Switched→C%d & Saved (>10cm: native edit clamps)</color>",
                          g_calNoticeSourceSlot, g_calNoticeProfileNum);
            return tmp;
        }
        if (g_calNoticeOverLimit) {
            std::snprintf(tmp, sizeof(tmp),
                          zh ? "<color=#FFDD66>⚠槽位%d已保存至原生(自定义%d)·超±10cm(原生滑块编辑会截断)</color>"
                             : "<color=#FFDD66>⚠Slot %d Saved→Native C%d (>10cm: native edit clamps)</color>",
                          g_calNoticeSourceSlot, g_calNoticeProfileNum);
            return tmp;
        }
        if (g_calNoticeSwitched) {
            std::snprintf(tmp, sizeof(tmp),
                          zh ? "<color=#66FF88>✔槽位%d已切至原生自定义%d并保存</color>"
                             : "<color=#66FF88>✔Slot %d Switched→Native C%d & Saved</color>",
                          g_calNoticeSourceSlot, g_calNoticeProfileNum);
            return tmp;
        }
        std::snprintf(tmp, sizeof(tmp),
                      zh ? "<color=#66FF88>✔槽位%d已保存至原生(自定义%d)</color>"
                         : "<color=#66FF88>✔Slot %d Saved→Native (Custom %d)</color>",
                      g_calNoticeSourceSlot, g_calNoticeProfileNum);
        return tmp;
    case CalNotice::NativeExportUntrusted:
        return zh ? "<color=#FF5555>✖导出失败·当前槽位未就绪</color>"
                  : "<color=#FF5555>✖Export Failed·Slot Untrusted</color>";
    case CalNotice::NativeExportSettingsOpen:
        return zh ? "<color=#FFAA44>✖请先关闭游戏原生设置界面</color>"
                  : "<color=#FFAA44>✖Close Beat Saber Settings First</color>";
    case CalNotice::NativeExportBusy:
        return zh ? "<color=#FFAA44>⏳原生配置正在保存·请稍候</color>"
                  : "<color=#FFAA44>⏳Native Save In Progress...</color>";
    case CalNotice::NativeExportSaveFailed:
        std::snprintf(tmp, sizeof(tmp),
                      zh ? "<color=#FF5555>✖槽位%d原生保存失败·请重试</color>"
                         : "<color=#FF5555>✖Slot %d Native Save Failed·Retry</color>",
                      g_calNoticeSourceSlot);
        return tmp;
    case CalNotice::NativeExportFailed:
        return zh ? "<color=#FF5555>✖导出失败·原生配置不可写</color>"
                  : "<color=#FF5555>✖Export Failed·Native Unwritable</color>";
    case CalNotice::None:
    default:
        return "";
    }
}

void UpdateDynamicTextRow(TMPro::TextMeshProUGUI* txt, std::string const& content) {
    if (!RawUnityAlive(txt)) return;
    auto go = txt->get_gameObject();
    if (!RawUnityAlive(go.ptr())) return;

    if (content.empty()) {
        txt->set_text(StringW(""));
        SetLayoutSize(go.ptr(), kContentW, 0.0f);
        go->SetActive(false);
        return;
    }

    go->SetActive(true);
    StringW sw(content);
    txt->set_text(sw);
    auto pref = txt->GetPreferredValues(sw, kContentW, 1000.0f);
    float h = std::isfinite(pref.y) ? std::clamp(pref.y + 1.0f, 4.2f, 18.0f) : 5.5f;
    SetLayoutSize(go.ptr(), kContentW, h);
}

void RefreshScrollLayout() {
    if (!UnityAlive(g_scrollViewContent)) return;
    auto* svc = g_scrollViewContent.ptr();
    if (UnityAlive(g_tabContainer) && g_tabContainer.ptr()->get_activeInHierarchy()) {
        auto rect = svc->get_transform().try_cast<UnityEngine::RectTransform>().value_or(nullptr);
        if (RawUnityAlive(rect.ptr())) {
            UnityEngine::UI::LayoutRebuilder::ForceRebuildLayoutImmediate(rect.ptr());
        }
    }
    svc->dirty = true;
}

void UpdateGameplayCalDisplay() {
    if (!EnsureTabAlive()) return;

    int liveL = GameplayCalibrator::GetLiveAdjustCount(0);
    int liveR = GameplayCalibrator::GetLiveAdjustCount(1);
    int totalLive = liveL + liveR;
    auto const& cfg = GetTweakConfig();
    bool zh = (GetLanguage() == Language::Chinese);
    bool liveOn = cfg.liveAutoCal;
    bool modOn = cfg.enabled;
    bool slotTrusted = IsActiveSlotTrusted();
    bool saveFailed = LastConfigSaveFailed();
    g_lastObservedSaveFailed = saveFailed;

    std::string liveStatus;
    auto appendPart = [&liveStatus](std::string_view part) {
        if (part.empty()) return;
        if (!liveStatus.empty()) liveStatus += "  ";
        liveStatus.append(part);
    };

    if (liveOn) {
        if (!modOn) {
            appendPart(zh ? "<color=#888888>[Mod已禁用]</color>"
                          : "<color=#888888>[Mod Disabled]</color>");
        } else if (!slotTrusted) {
            appendPart(zh ? "<color=#FF5555>[实时调已阻止·当前槽位未就绪]</color>"
                          : "<color=#FF5555>[LIVE BLOCKED·Slot Untrusted]</color>");
        } else {
            auto protStatus = GameplayCalibrator::GetScoreProtectionStatus();
            switch (protStatus) {
            case GameplayCalibrator::ProtectionStatus::ActiveBlocked:
                appendPart(zh ? "<color=#FFAA44>[实时调·MetaCore已禁自动上传]</color>"
                              : "<color=#FFAA44>[LIVE·MetaCore Auto-Upload Off]</color>");
                break;
            case GameplayCalibrator::ProtectionStatus::ReadyInMenu:
                appendPart(zh ? "<color=#FFAA44>[实时调·MetaCore就绪(局内禁自动上传)]</color>"
                              : "<color=#FFAA44>[LIVE·MetaCore Ready(No Auto-Upload)]</color>");
                break;
            case GameplayCalibrator::ProtectionStatus::MissingMetaCore:
                appendPart(zh ? "<color=#FF5555>[实时调已阻止·未检测到MetaCore]</color>"
                              : "<color=#FF5555>[LIVE BLOCKED·MetaCore Missing]</color>");
                break;
            case GameplayCalibrator::ProtectionStatus::VerificationFailed:
                appendPart(zh ? "<color=#FF5555>[实时调已阻止·成绩保护校验未通过]</color>"
                              : "<color=#FF5555>[LIVE BLOCKED·Protection Unverified]</color>");
                break;
            }
        }
    }

    if (totalLive > 0) {
        char liveTag[64] = "";
        std::snprintf(liveTag, sizeof(liveTag),
                      zh ? "<color=#66DDFF>上次实时调:%d/%d次</color>"
                         : "<color=#66DDFF>Last Live:%d/%d</color>",
                      liveL, liveR);
        appendPart(liveTag);
    }

    if (saveFailed && g_calNotice != CalNotice::LocalSaveFailed &&
        g_calNotice != CalNotice::NativeImportSaveFailed) {
        appendPart(zh ? "<color=#FFAA44>⚠配置待重试保存</color>"
                      : "<color=#FFAA44>⚠Config Save Retrying</color>");
    }

    if (UnityAlive(g_calStatusText)) {
        UpdateDynamicTextRow(g_calStatusText.ptr(), liveStatus);
    }
    if (UnityAlive(g_noticeText)) {
        UpdateDynamicTextRow(g_noticeText.ptr(), FormatCalNotice(g_calNotice, zh));
    }
    RefreshScrollLayout();
}

HandTweakConfig& SelectedHand() {
    return g_selectedHand == 0 ? GetTweakConfig().left : GetTweakConfig().right;
}

void SyncIncrements() {
    if (!EnsureTabAlive()) return;
    auto const& h = SelectedHand();
    float vals[7] = {h.pivot.x * 100.0f, h.pivot.y * 100.0f, h.pivot.z * 100.0f,
                     h.zOffset * 100.0f,
                     h.rotationEuler.x, h.rotationEuler.y, h.rotationEuler.z};
    g_syncingUI = true;
    for (int i = 0; i < 7; ++i) {
        if (UnityAlive(g_increments[i])) {
            auto* s = g_increments[i].ptr();
            s->set_Value(vals[i]);
            // Keep BSML's SliderSetting::lastValue synchronized with the programmatic value
            // so switching hands/slots/resetting/importing never swallows the first user step.
            s->lastValue = s->get_Value();
        }
    }
    g_syncingUI = false;
}

void UpdateHandButtonColors() {
    if (!EnsureTabAlive() || !UnityAlive(g_leftBtn) || !UnityAlive(g_rightBtn)) return;

    auto setBgColor = [](UnityEngine::UI::Button* btn, UnityEngine::Color c) {
        btn->set_transition(UnityEngine::UI::Selectable_Transition::None);
        auto* img = btn->GetComponent<UnityEngine::UI::Image*>();
        if (RawUnityAlive(img)) img->set_color(c);
    };

    setBgColor(g_leftBtn.ptr(), g_selectedHand == 0
        ? UnityEngine::Color{1.0f, 0.4f, 0.4f, 1.0f}
        : UnityEngine::Color{0.5f, 0.5f, 0.5f, 0.6f});
    setBgColor(g_rightBtn.ptr(), g_selectedHand == 1
        ? UnityEngine::Color{0.4f, 0.4f, 1.0f, 1.0f}
        : UnityEngine::Color{0.5f, 0.5f, 0.5f, 0.6f});

    auto& s = I18n();
    if (UnityAlive(g_mirrorBtn)) {
        auto* tmp = g_mirrorBtn.ptr()->GetComponentInChildren<TMPro::TextMeshProUGUI*>(true);
        if (RawUnityAlive(tmp)) tmp->set_text(StringW(g_selectedHand == 0 ? s.mirrorToRight : s.mirrorToLeft));
    }
    if (UnityAlive(g_leftBtn)) {
        auto* tmp = g_leftBtn.ptr()->GetComponentInChildren<TMPro::TextMeshProUGUI*>(true);
        if (RawUnityAlive(tmp)) tmp->set_text(StringW(g_selectedHand == 0 ? s.leftHandCheck : s.leftHand));
    }
    if (UnityAlive(g_rightBtn)) {
        auto* tmp = g_rightBtn.ptr()->GetComponentInChildren<TMPro::TextMeshProUGUI*>(true);
        if (RawUnityAlive(tmp)) tmp->set_text(StringW(g_selectedHand == 1 ? s.rightHandCheck : s.rightHand));
    }
}

BSML::SliderSetting* MakeSlider(
    ::UnityW<::UnityEngine::Transform> parent,
    char const* label, float step, float val,
    float lo, float hi, std::function<void(float)> cb,
    float labelWidth = 0.0f) {
    if (labelWidth > 0.0f) {
        auto* row = BSML::Lite::CreateHorizontalLayoutGroup(parent);
        ConfigureRow(row, kHalfW, kSliderH, 0.0f);
        auto rp = row->get_transform();

        auto* labelVert = BSML::Lite::CreateVerticalLayoutGroup(rp);
        ConfigureCell(labelVert, labelWidth, kSliderH, true);
        auto* lbl = BSML::Lite::CreateText(labelVert->get_transform(), label, 3.6f);
        if (RawUnityAlive(lbl)) {
            lbl->set_alignment(TMPro::TextAlignmentOptions::Center);
        }

        auto* sliderVert = BSML::Lite::CreateVerticalLayoutGroup(rp);
        ConfigureCell(sliderVert, kHalfW - labelWidth, kSliderH, false);
        sliderVert->set_childAlignment(UnityEngine::TextAnchor::MiddleRight);
        auto* slider = BSML::Lite::CreateSliderSetting(sliderVert->get_transform(), "", step, val,
                                                       lo, hi, 0.2f, true, {0, 0}, std::move(cb));
        if (RawUnityAlive(slider)) {
            // BSMLSlider itself is 52u wide anchored to the right edge of BSMLSliderSetting.
            // Anchor the outer pivot explicitly at the right edge (1.0, 0.5) so 0.72x scaling
            // (37.44u) stays strictly inside [1.56u, 39.0u] of sliderVert without encroaching
            // left into the X/Y/Z axis label cell.
            auto sliderRect = slider->get_transform().try_cast<UnityEngine::RectTransform>().value_or(nullptr);
            if (RawUnityAlive(sliderRect.ptr())) {
                sliderRect->set_pivot({1.0f, 0.5f});
                sliderRect->set_sizeDelta({52.0f, kSliderH});
            }
            slider->get_transform()->set_localScale({0.72f, 0.92f, 1.0f});
            slider->lastValue = slider->get_Value();
        }
        return slider;
    }
    auto* slider = BSML::Lite::CreateSliderSetting(parent, label, step, val,
                                                   lo, hi, 0.2f, true, {0, 0}, std::move(cb));
    if (RawUnityAlive(slider)) {
        SetLayoutSize(slider->get_gameObject(), kContentW, kZSliderH);
        slider->lastValue = slider->get_Value();
    }
    return slider;
}

void BuildTabContent(UnityEngine::GameObject* container, bool firstActivation) {
    if (!firstActivation && UnityAlive(g_tabContainer) && g_tabContainer.ptr() == container) {
        if (g_needsTabRebuild) {
            // Deferred language-change rebuild runs ONLY while container is confirmed active!
            if (!container->get_activeInHierarchy()) {
                return;
            }
            g_needsTabRebuild = false;
            DestroyTabChildren(container);
            ClearWidgetRefs();
            // Fall through to full rebuild below.
        } else {
            g_uiNeedsRefresh = false;
            g_pendingSlotDropdownResync = false;
            SyncPassiveTabDisplayName();
            SyncDropdownsFromConfig();
            SyncIncrements();
            UpdateHandButtonColors();
            UpdateSyncButtonsInteractable();
            UpdateGameplayCalDisplay();
            return;
        }
    }

    g_tabContainer = container;
    if (!container->get_activeInHierarchy()) {
        g_needsTabRebuild = true;
        g_uiNeedsRefresh = true;
        SyncPassiveTabDisplayName();
        return;
    }

    g_uiNeedsRefresh = false;
    g_needsTabRebuild = false;
    g_pendingSlotDropdownResync = false;
    ClearWidgetRefs();
    SyncDropdownStrings();
    SyncPassiveTabDisplayName();

    auto& s = I18n();
    auto& cfg = GetTweakConfig();
    PaperLogger.info("Building settings tab (v8 scroll + async sync, activeSlot={})", cfg.activeSlot);

    auto parent = container->get_transform();

    // ── Scrollable container filling the entire GameplaySetup mod-tab ───
    UnityEngine::GameObject* scrollContent = BSML::Lite::CreateScrollView(parent);
    UnityEngine::Transform* vl_transform = nullptr;
    UnityEngine::RectTransform* scrollContentParentRect = nullptr;
    UnityEngine::RectTransform* viewportRect = nullptr;

    if (RawUnityAlive(scrollContent)) {
        auto* ext = scrollContent->GetComponent<BSML::ExternalComponents*>();
        if (RawUnityAlive(ext)) {
            auto* scrollView = ext->Get<BSML::ScrollView*>();
            auto* scrollTransform = ext->Get<UnityEngine::RectTransform*>();
            if (RawUnityAlive(scrollTransform)) {
                scrollTransform->set_anchorMin({0.0f, 0.0f});
                scrollTransform->set_anchorMax({1.0f, 1.0f});
                scrollTransform->set_anchoredPosition({0.0f, 0.0f});
                scrollTransform->set_sizeDelta({0.0f, 0.0f});
            }
            if (RawUnityAlive(scrollView)) {
                scrollView->_pageStepNormalizedSize = 0.65f;
                viewportRect = scrollView->_viewport.ptr();
            }
        }

        auto* vl = scrollContent->GetComponent<UnityEngine::UI::VerticalLayoutGroup*>();
        if (RawUnityAlive(vl)) {
            vl->set_childControlHeight(true);
            vl->set_childForceExpandHeight(false);
            vl->set_childControlWidth(true);
            vl->set_childForceExpandWidth(false);
            vl->set_childAlignment(UnityEngine::TextAnchor::UpperCenter);
            vl->set_spacing(1.0f);
            vl->set_padding(UnityEngine::RectOffset::New_ctor(0, 0, 1, 2));
        }

        auto* contentLE = GetOrAddLayoutElement(scrollContent);
        if (RawUnityAlive(contentLE)) {
            contentLE->set_minWidth(kContentW);
            contentLE->set_preferredWidth(kContentW);
        }

        auto contentParent = scrollContent->get_transform()->get_parent();
        if (RawUnityAlive(contentParent.ptr())) {
            scrollContentParentRect = contentParent.try_cast<UnityEngine::RectTransform>().value_or(nullptr);
            auto* svc = contentParent->GetComponent<BSML::ScrollViewContent*>();
            if (RawUnityAlive(svc)) {
                g_scrollViewContent = svc;
            }
        }
        vl_transform = scrollContent->get_transform();
    } else {
        PaperLogger.warn("CreateScrollView returned null; falling back to VerticalLayoutGroup");
        auto* fallback = BSML::Lite::CreateVerticalLayoutGroup(parent);
        fallback->set_childControlHeight(true);
        fallback->set_childForceExpandHeight(false);
        fallback->set_childControlWidth(true);
        fallback->set_childForceExpandWidth(false);
        fallback->set_childAlignment(UnityEngine::TextAnchor::UpperCenter);
        fallback->set_spacing(1.0f);
        vl_transform = fallback->get_transform();
    }

    {
        // ── Enable toggle + Gesture mode dropdown (same row) ────────────
        {
            auto* topRow = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
            ConfigureRow(topRow, kContentW, kDropRowH);
            auto trp = topRow->get_transform();

            auto* toggleVert = BSML::Lite::CreateVerticalLayoutGroup(trp);
            ConfigureCell(toggleVert, kHalfW, kDropRowH, true);
            auto* enableToggle = BSML::Lite::CreateToggle(toggleVert->get_transform(), s.enable, cfg.enabled, [](bool v) {
                GestureController::CancelActiveGrab("UI enable toggle");
                GetTweakConfig().enabled = v;
                GameplayCalibrator::SyncScoreSubmission();
                OffsetController::Refresh();
                bool saved = SaveSettingsOnly();
                GameplayCalibrator::NotifyOffsetsChanged();
                if (saved) g_calNotice = CalNotice::None;
                UpdateGameplayCalDisplay();
            });
            if (RawUnityAlive(enableToggle)) {
                SetLayoutSize(enableToggle->get_gameObject(), kHalfW, kDropRowH);
                if (RawUnityAlive(enableToggle->text)) {
                    enableToggle->text->set_fontSize(3.5f);
                }
            }

            auto* dropVert = BSML::Lite::CreateVerticalLayoutGroup(trp);
            ConfigureCell(dropVert, kHalfW, kDropRowH, true);
            int curModeIdx = ModeToIndex(cfg.adjustmentMode);
            g_modeDropdown = BSML::Lite::CreateDropdown(
                dropVert->get_transform(), StringW(s.adjustment),
                StringW(kModeNames[curModeIdx]),
                kModeNames,
                std::function<void(StringW)>([](StringW val) {
                    if (g_suppressDropdownCallbacks) return;
                    std::string str(val);
                    PaperLogger.info("ModeDropdown: '{}'", str);
                    for (int i = 0; i < (int)kModeNames.size(); ++i) {
                        if (str == kModeNames[i]) {
                            if (GetTweakConfig().adjustmentMode != kModeValues[i]) {
                                GestureController::CancelActiveGrab("UI mode change");
                                GetTweakConfig().adjustmentMode = kModeValues[i];
                                PaperLogger.info("Mode set to: {}", kModeNames[i]);
                            }
                            break;
                        }
                    }
                    SaveSettingsOnly();
                    UpdateGameplayCalDisplay();
                }));
            ConfigureDropdownCell(g_modeDropdown.ptr(), kHalfW, kDropRowH);
            SetDropdownIndex(g_modeDropdown.ptr(), curModeIdx);
        }

        // ── Assigned button dropdown + Slot dropdown (same row) ─────────
        {
            auto* btnRow = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
            ConfigureRow(btnRow, kContentW, kDropRowH);
            auto brp = btnRow->get_transform();

            auto* btnVert = BSML::Lite::CreateVerticalLayoutGroup(brp);
            ConfigureCell(btnVert, kHalfW, kDropRowH, true);
            int curBtnIdx = ButtonToIndex(cfg.assignedButton);
            g_buttonDropdown = BSML::Lite::CreateDropdown(
                btnVert->get_transform(), StringW(s.assignedButton),
                StringW(kButtonNames[curBtnIdx]),
                kButtonNames,
                std::function<void(StringW)>([](StringW val) {
                    if (g_suppressDropdownCallbacks) return;
                    std::string str(val);
                    PaperLogger.info("ButtonDropdown: '{}'", str);
                    for (int i = 0; i < (int)kButtonNames.size(); ++i) {
                        if (str == kButtonNames[i]) {
                            if (GetTweakConfig().assignedButton != kButtonValues[i]) {
                                GestureController::CancelActiveGrab("UI button change");
                                GetTweakConfig().assignedButton = kButtonValues[i];
                            }
                            break;
                        }
                    }
                    SaveSettingsOnly();
                    UpdateGameplayCalDisplay();
                }));
            ConfigureDropdownCell(g_buttonDropdown.ptr(), kHalfW, kDropRowH);
            SetDropdownIndex(g_buttonDropdown.ptr(), curBtnIdx);

            auto* slotVert = BSML::Lite::CreateVerticalLayoutGroup(brp);
            ConfigureCell(slotVert, kHalfW, kDropRowH, true);
            int curSlotIdx = std::clamp(cfg.activeSlot - 1, 0, kSlotCount - 1);
            g_slotDropdown = BSML::Lite::CreateDropdown(
                slotVert->get_transform(), StringW(s.slotLabel),
                StringW(kSlotNames[curSlotIdx]),
                kSlotNames,
                std::function<void(StringW)>([](StringW val) {
                    if (g_suppressDropdownCallbacks) return;
                    std::string str(val);
                    PaperLogger.info("SlotDropdown: '{}'", str);
                    for (int i = 0; i < kSlotCount; ++i) {
                        if (str == kSlotNames[i]) {
                            if (!SwitchToSlot(i + 1)) {
                                // Restore dropdown selection immediately AND schedule a post-event
                                // resync on the next menu frame so HMUI SimpleTextDropdown's own
                                // multicast listener cannot leave the rejected label visible.
                                int actualIdx = std::clamp(GetTweakConfig().activeSlot - 1, 0, kSlotCount - 1);
                                if (UnityAlive(g_slotDropdown)) {
                                    SetDropdownIndex(g_slotDropdown.ptr(), actualIdx);
                                }
                                g_pendingSlotDropdownResync = true;
                                g_uiNeedsRefresh = true;
                                g_calNotice = CalNotice::SlotSaveFailed;
                                SyncIncrements();
                                UpdateHandButtonColors();
                                UpdateGameplayCalDisplay();
                                break;
                            }
                            OffsetController::Refresh();
                            g_pendingSlotDropdownResync = false;
                            g_calNotice = CalNotice::None;
                            SyncIncrements();
                            UpdateHandButtonColors();
                            UpdateGameplayCalDisplay();
                            break;
                        }
                    }
                }));
            ConfigureDropdownCell(g_slotDropdown.ptr(), kHalfW, kDropRowH);
            SetDropdownIndex(g_slotDropdown.ptr(), curSlotIdx);
        }

        // ── Hand selector ───────────────────────────────────────────────
        {
            auto* row = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
            ConfigureRow(row, kContentW, kBtnRowH);
            auto rp = row->get_transform();
            g_leftBtn = BSML::Lite::CreateUIButton(rp, s.leftHandCheck, []() {
                g_selectedHand = 0; SyncIncrements(); UpdateHandButtonColors();
            });
            ConfigureButton(g_leftBtn.ptr(), kHalfW, kBtnRowH, 3.5f);
            g_rightBtn = BSML::Lite::CreateUIButton(rp, s.rightHand, []() {
                g_selectedHand = 1; SyncIncrements(); UpdateHandButtonColors();
            });
            ConfigureButton(g_rightBtn.ptr(), kHalfW, kBtnRowH, 3.5f);
        }

        // ── 7 Increment settings ────────────────────────────────────────
        auto& h = SelectedHand();

        auto posCallback = [](int idx) {
            return [idx](float v) {
                if (g_syncingUI) return;
                GestureController::CancelActiveGrab("UI pos slider");
                float m = v * 0.01f;
                auto& pivot = SelectedHand().pivot;
                switch (idx) {
                case 0: pivot.x = m; break;
                case 1: pivot.y = m; break;
                case 2: pivot.z = m; break;
                default: return;
                }
                CommitSliderAndRefresh();
            };
        };
        auto rotCallback = [](int idx) {
            return [idx](float v) {
                if (g_syncingUI) return;
                GestureController::CancelActiveGrab("UI rot slider");
                auto& hand = SelectedHand();
                switch (idx) {
                case 0: hand.rotationEuler.x = v; break;
                case 1: hand.rotationEuler.y = v; break;
                case 2: hand.rotationEuler.z = v; break;
                default: return;
                }
                SyncQuatFromEuler(hand);
                CommitSliderAndRefresh();
            };
        };

        auto* HorizontalLayout6Dof = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
        ConfigureRow(HorizontalLayout6Dof, kContentW, k6DofH, kColGap);
        HorizontalLayout6Dof->set_childAlignment(UnityEngine::TextAnchor::UpperCenter);

        auto* VerLayoutXyz = BSML::Lite::CreateVerticalLayoutGroup(HorizontalLayout6Dof->get_transform());
        UnconstrainFitter(VerLayoutXyz->get_gameObject());
        VerLayoutXyz->set_childAlignment(UnityEngine::TextAnchor::UpperCenter);
        VerLayoutXyz->set_childControlWidth(true);
        VerLayoutXyz->set_childForceExpandWidth(false);
        VerLayoutXyz->set_childControlHeight(true);
        VerLayoutXyz->set_childForceExpandHeight(false);
        VerLayoutXyz->set_spacing(kSliderGap);
        SetLayoutSize(VerLayoutXyz->get_gameObject(), kHalfW, k6DofH);

        auto* VerLayoutRpy = BSML::Lite::CreateVerticalLayoutGroup(HorizontalLayout6Dof->get_transform());
        UnconstrainFitter(VerLayoutRpy->get_gameObject());
        VerLayoutRpy->set_childAlignment(UnityEngine::TextAnchor::UpperCenter);
        VerLayoutRpy->set_childControlWidth(true);
        VerLayoutRpy->set_childForceExpandWidth(false);
        VerLayoutRpy->set_childControlHeight(true);
        VerLayoutRpy->set_childForceExpandHeight(false);
        VerLayoutRpy->set_spacing(kSliderGap);
        SetLayoutSize(VerLayoutRpy->get_gameObject(), kHalfW, k6DofH);

        auto* posHdr = BSML::Lite::CreateText(VerLayoutXyz->get_transform(), s.posHeader, 3.6f);
        if (RawUnityAlive(posHdr)) {
            posHdr->set_alignment(TMPro::TextAlignmentOptions::Center);
            SetLayoutSize(posHdr->get_gameObject(), kHalfW, kHeaderH);
        }
        auto* rotHdr = BSML::Lite::CreateText(VerLayoutRpy->get_transform(), s.rotHeader, 3.6f);
        if (RawUnityAlive(rotHdr)) {
            rotHdr->set_alignment(TMPro::TextAlignmentOptions::Center);
            SetLayoutSize(rotHdr->get_gameObject(), kHalfW, kHeaderH);
        }

        constexpr float kLabelW = 6.0f;

        g_increments[0] = MakeSlider(VerLayoutXyz->get_transform(), "<color=#FF8888>X</color>",
                                     kPosStep, h.pivot.x * 100.0f, kPosMin, kPosMax, posCallback(0), kLabelW);
        g_increments[1] = MakeSlider(VerLayoutXyz->get_transform(), "<color=#88FF88>Y</color>",
                                     kPosStep, h.pivot.y * 100.0f, kPosMin, kPosMax, posCallback(1), kLabelW);
        g_increments[2] = MakeSlider(VerLayoutXyz->get_transform(), "<color=#8888FF>Z</color>",
                                     kPosStep, h.pivot.z * 100.0f, kPosMin, kPosMax, posCallback(2), kLabelW);
        g_increments[4] = MakeSlider(VerLayoutRpy->get_transform(), "<color=#FF8888>X</color>",
                                     kRotStep, h.rotationEuler.x, kRotMin, kRotMax, rotCallback(0), kLabelW);
        g_increments[5] = MakeSlider(VerLayoutRpy->get_transform(), "<color=#88FF88>Y</color>",
                                     kRotStep, h.rotationEuler.y, kRotMin, kRotMax, rotCallback(1), kLabelW);
        g_increments[6] = MakeSlider(VerLayoutRpy->get_transform(), "<color=#8888FF>Z</color>",
                                     kRotStep, h.rotationEuler.z, kRotMin, kRotMax, rotCallback(2), kLabelW);

        g_increments[3] = MakeSlider(vl_transform, s.zOffsetLabel,
                                     kPosStep, h.zOffset * 100.0f, kPosMin, kPosMax,
                                     [](float v) {
                                         if (g_syncingUI) return;
                                         GestureController::CancelActiveGrab("UI Z slider");
                                         SelectedHand().zOffset = v * 0.01f;
                                         CommitSliderAndRefresh();
                                     });

        // ── Reset & Mirror ──────────────────────────────────────────────
        {
            auto* row = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
            ConfigureRow(row, kContentW, kBtnRowH);
            auto rp = row->get_transform();
            auto* resetBtn = BSML::Lite::CreateUIButton(rp, s.resetOffset, []() {
                GestureController::CancelActiveGrab("UI reset button");
                auto& hand = SelectedHand();
                hand.pivot = {0, 0, 0}; hand.zOffset = 0;
                hand.rotation = {0, 0, 0, 1}; hand.rotationEuler = {0, 0, 0};
                CommitAndRefresh();
                SyncIncrements();
            });
            ConfigureButton(resetBtn, kHalfW, kBtnRowH, 3.5f);
            g_mirrorBtn = BSML::Lite::CreateUIButton(rp, s.mirrorToRight, []() {
                GestureController::CancelActiveGrab("UI mirror button");
                auto const& src = SelectedHand();
                auto& dst = (g_selectedHand == 0) ? GetTweakConfig().right : GetTweakConfig().left;
                dst.pivot = {-src.pivot.x, src.pivot.y, src.pivot.z};
                dst.zOffset = src.zOffset;
                dst.rotationEuler = {src.rotationEuler.x, -src.rotationEuler.y, -src.rotationEuler.z};
                SyncQuatFromEuler(dst);
                CommitAndRefresh();
            });
            ConfigureButton(g_mirrorBtn.ptr(), kHalfW, kBtnRowH, 3.5f);
        }

        // Sync hand button colors AND mirror button label AFTER g_mirrorBtn exists.
        UpdateHandButtonColors();

        // ── Import / Export with Native Beat Saber Controller Settings ──
        {
            auto* row = BSML::Lite::CreateHorizontalLayoutGroup(vl_transform);
            ConfigureRow(row, kContentW, kBtnRowH);
            auto rp = row->get_transform();
            g_importBtn = BSML::Lite::CreateUIButton(rp, s.importFromGame, []() {
                auto res = NativeOffsetSync::ImportFromNative();
                g_calNoticeProfileNum = res.profileNumber;
                g_calNoticeSourceSlot = res.sourceSlot;
                g_calNoticeSwitched = false;
                g_calNoticeOverLimit = false;
                if (res.ok) {
                    g_calNotice = res.saveFailed ? CalNotice::NativeImportSaveFailed
                                                 : CalNotice::NativeImportOk;
                    SyncIncrements();
                    UpdateHandButtonColors();
                } else {
                    switch (res.error) {
                    case NativeOffsetSync::SyncError::UntrustedSlot:
                        g_calNotice = CalNotice::NativeImportUntrusted;
                        break;
                    case NativeOffsetSync::SyncError::OutOfRange:
                        g_calNotice = CalNotice::NativeImportOutOfRange;
                        break;
                    case NativeOffsetSync::SyncError::SettingsOpen:
                        g_calNotice = CalNotice::NativeImportSettingsOpen;
                        break;
                    case NativeOffsetSync::SyncError::Busy:
                        g_calNotice = CalNotice::NativeImportBusy;
                        break;
                    default:
                        g_calNotice = CalNotice::NativeImportFailed;
                        break;
                    }
                }
                UpdateSyncButtonsInteractable();
                UpdateGameplayCalDisplay();
            });
            ConfigureButton(g_importBtn.ptr(), kHalfW, kBtnRowH, 3.3f);

            g_exportBtn = BSML::Lite::CreateUIButton(rp, s.exportToGame, []() {
                auto res = NativeOffsetSync::ExportToNative();
                g_calNoticeProfileNum = res.profileNumber;
                g_calNoticeSourceSlot = res.sourceSlot;
                g_calNoticeSwitched = res.switchedFromDefault;
                g_calNoticeOverLimit = res.posOverNativeSlider;
                if (res.pending) {
                    g_calNotice = CalNotice::NativeExportSaving;
                } else if (res.ok) {
                    g_calNotice = CalNotice::NativeExportDone;
                } else {
                    switch (res.error) {
                    case NativeOffsetSync::SyncError::UntrustedSlot:
                        g_calNotice = CalNotice::NativeExportUntrusted;
                        break;
                    case NativeOffsetSync::SyncError::SettingsOpen:
                        g_calNotice = CalNotice::NativeExportSettingsOpen;
                        break;
                    case NativeOffsetSync::SyncError::Busy:
                        g_calNotice = CalNotice::NativeExportBusy;
                        break;
                    case NativeOffsetSync::SyncError::SaveFailed:
                        g_calNotice = CalNotice::NativeExportSaveFailed;
                        break;
                    default:
                        g_calNotice = CalNotice::NativeExportFailed;
                        break;
                    }
                }
                UpdateSyncButtonsInteractable();
                UpdateGameplayCalDisplay();
            });
            ConfigureButton(g_exportBtn.ptr(), kHalfW, kBtnRowH, 3.3f);
            UpdateSyncButtonsInteractable();
        }

        // ── Live in-gameplay auto-tune toggle & dynamic 2-row status/notice ──
        {
            auto* liveToggle = BSML::Lite::CreateToggle(vl_transform, s.calLiveToggle, cfg.liveAutoCal, [](bool v) {
                GetTweakConfig().liveAutoCal = v;
                // Sync & roll back any active live blend BEFORE persisting global config.
                GameplayCalibrator::SyncScoreSubmission();
                SaveSettingsOnly();
                UpdateGameplayCalDisplay();
            });
            if (RawUnityAlive(liveToggle)) {
                SetLayoutSize(liveToggle->get_gameObject(), kContentW, kToggleH);
                if (RawUnityAlive(liveToggle->text)) {
                    liveToggle->text->set_fontSize(3.5f);
                }
            }

            g_calStatusText = BSML::Lite::CreateText(vl_transform, "", 2.8f);
            if (UnityAlive(g_calStatusText)) {
                auto* txt = g_calStatusText.ptr();
                txt->set_alignment(TMPro::TextAlignmentOptions::Center);
                txt->set_enableWordWrapping(true);
                SetLayoutSize(txt->get_gameObject(), kContentW, 0.0f);
            }

            g_noticeText = BSML::Lite::CreateText(vl_transform, "", 2.8f);
            if (UnityAlive(g_noticeText)) {
                auto* txt = g_noticeText.ptr();
                txt->set_alignment(TMPro::TextAlignmentOptions::Center);
                txt->set_enableWordWrapping(true);
                SetLayoutSize(txt->get_gameObject(), kContentW, 0.0f);
            }

            UpdateGameplayCalDisplay();
        }
    }

    if (RawUnityAlive(scrollContentParentRect)) {
        UnityEngine::UI::LayoutRebuilder::ForceRebuildLayoutImmediate(scrollContentParentRect);
        if (UnityAlive(g_scrollViewContent)) {
            g_scrollViewContent.ptr()->UpdateScrollView();
            g_scrollViewContent.ptr()->dirty = true;
        }
        auto contentRect = scrollContentParentRect->get_rect();
        float vpW = RawUnityAlive(viewportRect) ? viewportRect->get_rect().get_width() : -1.0f;
        float vpH = RawUnityAlive(viewportRect) ? viewportRect->get_rect().get_height() : -1.0f;
        PaperLogger.info("Settings tab scroll metrics: content={:.1f}x{:.1f}, viewport={:.1f}x{:.1f}",
                         contentRect.get_width(), contentRect.get_height(), vpW, vpH);
    }
}

}  // namespace

void RegisterSettingsTab() {
    SyncDropdownStrings();
    auto* gs = BSML::GameplaySetup::get_instance();
    if (!gs) { PaperLogger.error("GameplaySetup null"); return; }

    bool ok = gs->AddTab(
        std::function<void(UnityEngine::GameObject*, bool)>(&BuildTabContent),
        kStableGameplaySetupTabKey, BSML::MenuType::All);
    if (ok) {
        auto menus = gs->get_menus();
        if (menus && menus.size() > 0) {
            g_gameplaySetupMenu = reinterpret_cast<BSML::GameplaySetupMenu*>(menus[menus.size() - 1]);
            SyncPassiveTabDisplayName();
        }
    }
    PaperLogger.info("GameplaySetup AddTab: {}", ok);
}

void RebuildSettingsTab() {
    SyncDropdownStrings();
    SyncPassiveTabDisplayName();
    if (!EnsureTabAlive()) {
        return;
    }

    auto* containerPtr = g_tabContainer.ptr();
    // Never instantiate BSML sliders while GameplaySetup tab is hidden/inactive:
    // BSML GenericSliderSettingTag calls GetComponentInChildren<CustomFormatRangeValuesSlider*>()
    // without includeInactive=true and dereferences the result unconditionally.
    if (!containerPtr->get_activeInHierarchy()) {
        g_needsTabRebuild = true;
        g_uiNeedsRefresh = true;
        PaperLogger.info("RebuildSettingsTab: deferred until GameplaySetup tab becomes active");
        return;
    }

    g_needsTabRebuild = false;
    DestroyTabChildren(containerPtr);
    ClearWidgetRefs();
    BuildTabContent(containerPtr, true);
}

void SyncDropdownsToConfig() {
    if (g_suppressDropdownCallbacks || g_needsTabRebuild) return;
    if (!EnsureTabAlive() || !g_tabContainer.ptr()->get_activeInHierarchy()) return;
    if (UnityAlive(g_modeDropdown)) {
        auto* dd = g_modeDropdown.ptr();
        int idx = dd->index;
        if (idx >= 0 && idx < static_cast<int>(kModeValues.size())) {
            if (GetTweakConfig().adjustmentMode != kModeValues[idx]) {
                GestureController::CancelActiveGrab("UI mode dropdown sync");
                GetTweakConfig().adjustmentMode = kModeValues[idx];
                SaveSettingsOnly();
                UpdateGameplayCalDisplay();
            }
        }
    }
    if (UnityAlive(g_buttonDropdown)) {
        auto* dd = g_buttonDropdown.ptr();
        int idx = dd->index;
        if (idx >= 0 && idx < static_cast<int>(kButtonValues.size())) {
            if (GetTweakConfig().assignedButton != kButtonValues[idx]) {
                GestureController::CancelActiveGrab("UI button dropdown sync");
                GetTweakConfig().assignedButton = kButtonValues[idx];
                SaveSettingsOnly();
                UpdateGameplayCalDisplay();
            }
        }
    }
}

void SyncSlidersFromConfig() {
    SyncIncrements();
}

void RefreshGameplayCalUI() {
    if (!NativeOffsetSync::IsExportInFlight()) {
        if (!IsActiveSlotTrusted()) {
            g_calNotice = CalNotice::LocalSaveReadOnly;
        } else if (LastConfigSaveFailed()) {
            g_calNotice = CalNotice::LocalSaveFailed;
        } else {
            g_calNotice = CalNotice::None;
        }
    }
    g_uiNeedsRefresh = true;
}

void RequestSlidersSync() {
    g_uiNeedsRefresh = true;
}

void FlushPendingSettingsTabRefresh() {
    // Always poll async native export tasks on main thread even while the tab is hidden
    // so completion/failure is logged promptly and reflected as soon as the tab is active.
    NativeOffsetSync::SyncResult exportDone{};
    if (NativeOffsetSync::PollPendingExport(exportDone)) {
        g_calNoticeProfileNum = exportDone.profileNumber;
        g_calNoticeSourceSlot = exportDone.sourceSlot;
        g_calNoticeSwitched = exportDone.switchedFromDefault;
        g_calNoticeOverLimit = exportDone.posOverNativeSlider;
        g_calNotice = exportDone.ok ? CalNotice::NativeExportDone : CalNotice::NativeExportSaveFailed;
        g_uiNeedsRefresh = true;
    }

    bool const saveFailedNow = LastConfigSaveFailed();
    if (saveFailedNow != g_lastObservedSaveFailed) {
        if (!saveFailedNow && (g_calNotice == CalNotice::LocalSaveFailed ||
                               g_calNotice == CalNotice::NativeImportSaveFailed)) {
            g_calNotice = CalNotice::None;
        }
        g_uiNeedsRefresh = true;
    }

    if (!g_uiNeedsRefresh && !g_needsTabRebuild && !g_pendingSlotDropdownResync) return;
    if (!EnsureTabAlive()) {
        g_uiNeedsRefresh = false;
        g_needsTabRebuild = false;
        g_pendingSlotDropdownResync = false;
        return;
    }
    if (!g_tabContainer.ptr()->get_activeInHierarchy()) return;

    if (g_needsTabRebuild) {
        RebuildSettingsTab();
        return;
    }

    if (g_pendingSlotDropdownResync) {
        g_pendingSlotDropdownResync = false;
        if (UnityAlive(g_slotDropdown)) {
            int actualIdx = std::clamp(GetTweakConfig().activeSlot - 1, 0, kSlotCount - 1);
            SetDropdownIndex(g_slotDropdown.ptr(), actualIdx);
        }
    }

    if (g_uiNeedsRefresh) {
        g_uiNeedsRefresh = false;
        SyncIncrements();
        UpdateSyncButtonsInteractable();
        UpdateGameplayCalDisplay();
    }
}
