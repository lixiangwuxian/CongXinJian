#include "ui/mod_settings.hpp"

#include "config.hpp"
#include "i18n.hpp"
#include "main.hpp"
#include "ui/settings_tab.hpp"

#include "bsml/shared/BSML-Lite/Creation/Layout.hpp"
#include "bsml/shared/BSML-Lite/Creation/Settings.hpp"
#include "bsml/shared/BSML-Lite/Creation/Text.hpp"
#include "bsml/shared/BSML/Components/Settings/DropdownListSetting.hpp"
#include "bsml/shared/BSML/Settings/BSMLSettings.hpp"

#include "HMUI/ViewController.hpp"
#include "TMPro/TextMeshProUGUI.hpp"

#include "UnityEngine/GameObject.hpp"
#include "UnityEngine/Object.hpp"
#include "UnityEngine/Transform.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <string_view>

namespace {

std::array<std::string_view, 2> kLangNames = {"中文", "English"};
SafePtrUnity<BSML::DropdownListSetting> g_langDropdown{};
SafePtrUnity<TMPro::TextMeshProUGUI> g_langLabel{};
bool g_suppressLangCallback = false;

void SyncLanguageDropdown() {
    if (g_langLabel.isAlive() &&
        UnityEngine::Object::op_Implicit_bool(g_langLabel.ptr())) {
        g_langLabel.ptr()->set_text(StringW(I18n().languageLabel));
    }
    if (!g_langDropdown.isAlive() ||
        !UnityEngine::Object::op_Implicit_bool(g_langDropdown.ptr())) {
        return;
    }
    int curLang = static_cast<int>(GetLanguage());
    if (curLang < 0 || curLang >= static_cast<int>(kLangNames.size())) {
        curLang = 1;
    }
    struct SuppressGuard {
        bool& flag;
        bool prev;
        explicit SuppressGuard(bool& f) : flag(f), prev(f) { flag = true; }
        ~SuppressGuard() { flag = prev; }
    } guard{g_suppressLangCallback};

    auto* dd = g_langDropdown.ptr();
    dd->index = curLang;
    if (dd->dropdown != nullptr && UnityEngine::Object::op_Implicit_bool(dd->dropdown)) {
        dd->dropdown->SelectCellWithIdx(curLang);
    }
    dd->UpdateState();
}

void BuildModSettings(HMUI::ViewController* vc, bool firstActivation,
                      bool /*addedToHierarchy*/, bool /*screenSystemEnabling*/) {
    if (!firstActivation) {
        SyncLanguageDropdown();
        return;
    }

    auto parent = vc->get_transform();

    auto* vert = BSML::Lite::CreateVerticalLayoutGroup(parent);
    auto vt = vert->get_transform();

    int curLang = static_cast<int>(GetLanguage());
    if (curLang < 0 || curLang >= static_cast<int>(kLangNames.size())) {
        curLang = 1;
    }

    g_langDropdown = BSML::Lite::CreateDropdown(vt, StringW(I18n().languageLabel),
        StringW(kLangNames[curLang]),
        kLangNames,
        std::function<void(StringW)>([](StringW val) {
            if (g_suppressLangCallback) return;
            std::string s(val);
            int lang = (s == "中文") ? 0 : 1;
            if (static_cast<int>(GetLanguage()) == lang) return;
            SetLanguage(static_cast<Language>(lang));
            GetTweakConfig().language = lang;
            if (!SaveGlobalConfigOnly()) {
                PaperLogger.error("ModSettings: failed saving language={} to global config", lang);
            }
            SyncLanguageDropdown();
            RebuildSettingsTab();
        })
    );

    g_langLabel.clear();
    if (g_langDropdown.isAlive() &&
        UnityEngine::Object::op_Implicit_bool(g_langDropdown.ptr())) {
        auto ddParent = g_langDropdown.ptr()->get_transform()->get_parent();
        if (ddParent && UnityEngine::Object::op_Implicit_bool(ddParent.ptr())) {
            auto labelTr = ddParent->Find("Label");
            if (labelTr && UnityEngine::Object::op_Implicit_bool(labelTr.ptr())) {
                auto* lbl = labelTr->GetComponent<TMPro::TextMeshProUGUI*>();
                if (lbl != nullptr && UnityEngine::Object::op_Implicit_bool(lbl)) {
                    g_langLabel = lbl;
                }
            }
        }
    }

    // BSML::Lite::CreateDropdown compares UTF-8 std::string_view against UTF-16 StringW
    // via beatsaber-hook's strcomp, which fails on non-ASCII strings and falls back to idx 0.
    SyncLanguageDropdown();
}

}  // namespace

void RegisterModSettings() {
    auto* settings = BSML::BSMLSettings::get_instance();
    if (!settings) {
        PaperLogger.error("BSMLSettings null");
        return;
    }

    bool ok = settings->TryAddSettingsMenu(
        std::function<void(HMUI::ViewController*, bool, bool, bool)>(&BuildModSettings),
        "CongXinJian");
    PaperLogger.info("BSMLSettings AddMenu: {}", ok);
}
