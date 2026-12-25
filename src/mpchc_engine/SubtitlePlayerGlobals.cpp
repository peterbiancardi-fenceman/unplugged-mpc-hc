// Player globals the MPCVR allocator-presenter reads, defined for the headless engine.
//
// In mpc-hc.exe these live in MainFrm.cpp and are mutated by the player: external
// subtitle files loaded alongside the media (g_bExternalSubtitle, and its timing
// variant), the playback rate (g_dRate), and the segment start used to offset external
// subtitle times (g_tSegmentStart). The presenter uses them only to time external
// subtitles against the video; the engine has no external-subtitle feature, so the
// honest values are the defaults: no external subtitles, rate 1.0, segment start 0.
//
// Defined here rather than compiled from MainFrm.cpp because MainFrm.cpp IS the player
// UI — thousands of lines of MFC frame, bars and dialogs that the engine must never
// depend on. If external subtitle support is ever added to the engine, these become
// real state and move next to it.
#include "MpcPlayer.h"
#include "../filters/renderer/VideoRenderers/RenderersSettings.h"
#include "../Subtitles/SubRendererSettings.h"
#include <mutex>                          // ClipGuard 1.17.2: guards the live subtitle style

bool g_bExternalSubtitleTime = false;
bool g_bExternalSubtitle = false;
double g_dRate = 1.0;
REFERENCE_TIME g_tSegmentStart = 0;

// ── player symbols the subtitle stack references, defined here for the engine ──
//
// In mpc-hc.exe these live in AppSettings.cpp / VersionInfo.cpp / FGFilterLAV.cpp —
// files that are the player UI itself (a 204 KB settings blob, the about-box version
// string, the LAV filter-graph table). Pulling any of them into the engine would drag
// the frame window in behind it, which is the coupling ISubtitleHost exists to avoid.
// The presenter and the subpic queue only READ these, and only fields whose defaults
// are what a fresh MPC-HC install has, so default-constructed settings are the honest
// equivalent: no user overrides exist in this process to honour.

CRenderersSettings& GetRenderersSettings()
{
    // MPC-HC's own defaults; the queue reads nSize et al. fontScaleOverride has no default of its own:
    // MPC-HC sets it to 1.0 in CAppSettings::UpdateRenderersData. Left at 0 every text line has size 0.
    static CRenderersSettings s = [] {
        CRenderersSettings d;
        d.fResetDevice = false;
        d.subPicVerticalShift = 0;
        d.fontScaleOverride = 1.0;
        return d;
    }();
    return s;
}

// ClipGuard 1.17.2: the engine's live default subtitle style. mpc-hc.exe reads the user's
// subtitle style from the registry; the headless engine has no registry UI, so the player
// feeds it here through ApplySettingsFlat ("sub.*"), held in this one global and copied
// out at subtitle Open. The base size is a notch smaller than mpc-hc's fixed 18, which a
// Valerion user reported as "way too big" on AVS.
static std::mutex          g_subStyleMtx;
static SubRendererSettings g_subStyle = [] {
    SubRendererSettings s;
    s.defaultStyle.fontSize = 18.0 * 75 / 100.0;   // default 75 % -> 13.5
    return s;
}();

// colours[0] is the fill colour, COLORREF 0x00BBGGRR.
static const COLORREF kSubColours[] = {
    0x00FFFFFF,   // 0 White
    0x0000FFFF,   // 1 Yellow
    0x00FFFF00,   // 2 Cyan
    0x00C0C0C0,   // 3 Light grey
    0x0000FF00,   // 4 Green
};
static const wchar_t* const kSubFonts[] = {
    L"Calibri", L"Arial", L"Verdana", L"Tahoma", L"Segoe UI", L"Georgia",
};

void SetSubStyleSizePct(int pct)
{
    if (pct < 25)  pct = 25;   // 1.18.1: was 50
    if (pct > 150) pct = 150;
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subStyle.defaultStyle.fontSize = 18.0 * pct / 100.0;
}
void SetSubStyleColour(int idx)
{
    if (idx < 0 || idx >= (int)(sizeof(kSubColours) / sizeof(kSubColours[0]))) idx = 0;
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subStyle.defaultStyle.colors[0] = kSubColours[idx];
}
void SetSubStyleFont(int idx)
{
    if (idx < 0 || idx >= (int)(sizeof(kSubFonts) / sizeof(kSubFonts[0]))) idx = 0;
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subStyle.defaultStyle.fontName = kSubFonts[idx];
}
void SetSubStylePlace(int idx)
{
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    STSStyle& st = g_subStyle.defaultStyle;
    switch (idx) {
        default:
        case 0: st.scrAlignment = 2; st.marginRect.bottom = 20; break;   // Bottom
        case 1: st.scrAlignment = 2; st.marginRect.bottom = 60; break;   // Bottom (higher)
        case 2: st.scrAlignment = 5; break;                              // Middle
        case 3: st.scrAlignment = 8; st.marginRect.top = 20; break;      // Top
    }
}

// ClipGuard 1.18.1: MPC-HC's Override placement, same defaults as CAppSettings
// (fOverridePlacement false, nHorPos 50, nVerPos 90).
static bool g_subOvr = false;
static int  g_subHorPct = 50;
static int  g_subVerPct = 90;

void SetSubOverridePlacement(bool on)
{
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subOvr = on;
}
void SetSubPlacementHorPct(int pct)
{
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subHorPct = pct;
}
void SetSubPlacementVerPct(int pct)
{
    if (pct < 0)   pct = 0;
    if (pct > 100) pct = 100;
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    g_subVerPct = pct;
}
void GetSubPlacement(bool& on, int& horPct, int& verPct)
{
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    on = g_subOvr; horPct = g_subHorPct; verPct = g_subVerPct;
}

SubRendererSettings GetSubRendererSettings()
{
    std::lock_guard<std::mutex> lk(g_subStyleMtx);
    return g_subStyle;
}

namespace VersionInfo
{
    // Signature matches src/mpc-hc/VersionInfo.h. The presenter logs it; the engine has
    // no about-box, so it reports what is actually running.
    CString GetVersionString()
    {
        return CString(L"Unplugged engine (internal subtitle host)");
    }
}

// LAV Video decoder CLSID, value copied verbatim from src/mpc-hc/FGFilterLAV.h:27.
// Defined here because the defining TU over there (FGFilterLAV.cpp, which includes
// initguid.h) is player code; adding initguid to a SHARED file would double-define it
// inside mpc-hc.exe. IPinHook.cpp only compares against it.
#include <initguid.h>
DEFINE_GUID(GUID_LAVVideo,
    0xEE30215D, 0x164F, 0x4A92, 0xA4, 0xEB, 0x9D, 0x4C, 0x13, 0x39, 0x0F, 0x9F);
