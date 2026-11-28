#pragma once

#include <psp2/apputil.h>
#include <psp2/system_param.h>

namespace ps5 {

enum class UiLang : int {
    ES = 0,
    EN = 1
};

class I18n {
public:
    static void detectSystemLanguage() {
        int lang = SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
        if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &lang) >= 0) {
            currentLang() = (lang == SCE_SYSTEM_PARAM_LANG_SPANISH) ? UiLang::ES : UiLang::EN;
        } else {
            currentLang() = UiLang::ES;
        }
    }

    static UiLang lang() { return currentLang(); }
    static bool isSpanish() { return currentLang() == UiLang::ES; }
    static const char* langCode() { return isSpanish() ? "es" : "en"; }
    static void setLang(UiLang l) { currentLang() = l; }
    static void toggle() { currentLang() = isSpanish() ? UiLang::EN : UiLang::ES; }

    static const char* tr(const char* es, const char* en) {
        return isSpanish() ? es : en;
    }

private:
    static UiLang& currentLang() {
        static UiLang gLang = UiLang::ES;
        return gLang;
    }
};

} // namespace ps5
