#pragma once
#include "OpenTypeLangTags.h"
#include "STSStyle.h"

class SubRendererSettings {
public:
    SubRendererSettings() {}
    virtual ~SubRendererSettings() {}

    STSStyle defaultStyle;
    bool overrideDefaultStyle = false;
    bool overrideAllStyles = false;

    bool renderSSAUsingLibass = false;
    bool renderSRTUsingLibass = false;

    OpenTypeLang::HintStr openTypeLangHint = { 0 };
};

extern SubRendererSettings GetSubRendererSettings();

// ClipGuard 1.17.2: user-selectable subtitle style, fed from the player's Subtitles
// settings through ApplySettingsFlat ("sub.*"). These update the engine's default
// subtitle style (what SRT and any unstyled subtitle use); GetSubRendererSettings()
// returns it. Subtitles that carry their own styles (ASS/SSA) are left untouched.
void SetSubStyleSizePct(int pct);   // 25..150 % of the base size (default 75; 1.18.1: was 50..150)
void SetSubStyleColour(int idx);    // 0 White, 1 Yellow, 2 Cyan, 3 Light grey, 4 Green
void SetSubStyleFont(int idx);      // 0 Calibri, 1 Arial, 2 Verdana, 3 Tahoma, 4 Segoe UI, 5 Georgia
void SetSubStylePlace(int idx);     // 0 Bottom, 1 Bottom (higher), 2 Middle, 3 Top

// ClipGuard 1.18.1: MPC-HC's "Override placement" (Options > Subtitles): on / off, horizontal
// and vertical position in % (MPC-HC defaults 50 / 90). Applied the way CMainFrame does it,
// through CRenderedTextSubtitle::SetAlignment / CVobSubSettings::SetAlignment.
void SetSubOverridePlacement(bool on);
void SetSubPlacementHorPct(int pct);   // 0..100
void SetSubPlacementVerPct(int pct);   // 0..100
void GetSubPlacement(bool& on, int& horPct, int& verPct);
