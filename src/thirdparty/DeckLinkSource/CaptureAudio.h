// CaptureAudio.h — ClipGuard Media Player 2.69.0: plays the capture card's HDMI audio.
//
// Only when ClipGuard Media Player asks for it: the player creates the shared block
// "Local\ClipGuard_CaptureAudio" (magic "CGA1", enabled = 1). Without it (Unplugged,
// or any other host) nothing here runs and the filter stays video-only, exactly as
// before.
//
// The SDK callback hands each audio packet to Push() (a copy into a ring, no waiting).
// A render thread plays the ring on the default Windows playback device (the one the
// player's own audio renderer uses), WASAPI exclusive when the device allows it,
// shared otherwise. The sound is held back by the picture's look-ahead (frames from
// the player, at the capture frame rate) plus the player's "Game audio delay" trim.
//
// Bitstream guard: a Dolby / DTS bitstream (IEC 61937) carried over HDMI arrives at
// the card as if it were PCM, and played as PCM it is loud noise. Its burst preamble
// (Pa = 0xF872, Pb = 0x4E1F) is looked for in every packet; while it is seen (and for
// 2 s after) the sound is replaced with silence, and what is already queued is
// cleared. Only real PCM (a PS5 game set to Linear PCM, a PC) is ever played.

#pragma once

#include <windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cmath>

struct CgCaptureAudioShm {          // written by ClipGuard Media Player (ClipGuardPlex.cs)
    volatile LONG magic;            // 'CGA1'
    volatile LONG version;          // 1
    volatile LONG enabled;          // 1 = play the card's audio
    volatile LONG lookAhead;        // frames the picture is held back (0 .. 48 since 2.244.24; used only without the renderer's figures)
    volatile LONG trimMs;           // 2.194.0: the files' lip sync (+ RIFE's), ms
    // 2.70.0: written back here, for the player's Info card
    volatile LONG state;            // 0 off, 1 PCM playing, 2 bitstream (muted), 3 no sound on the card
    volatile LONG active;           // channels carrying sound in the last second
    volatile LONG device;           // 0 none, 1 exclusive, 2 shared
    volatile LONG outCh;            // weekend 17: the channels played (0 while none), written before device
};

class CaptureAudio {
public:
    typedef void (*LogFn)(void* ctx, const char* line);

    CaptureAudio() { InitializeCriticalSection(&m_cs); }
    ~CaptureAudio() {
        Stop();
        if (m_shm) UnmapViewOfFile((LPCVOID)m_shm);
        if (m_map) CloseHandle(m_map);
        if (m_lz) UnmapViewOfFile((LPCVOID)m_lz);
        if (m_lzMap) CloseHandle(m_lzMap);
        DeleteCriticalSection(&m_cs);
    }

    void SetLog(void* ctx, LogFn fn) { m_logCtx = ctx; m_logFn = fn; }

    // True when ClipGuard Media Player has asked for the card's audio.
    bool Wanted() {
        if (!m_shm) {
            m_map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, L"Local\\ClipGuard_CaptureAudio");
            if (!m_map) return false;
            m_shm = (CgCaptureAudioShm*)MapViewOfFile(m_map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(CgCaptureAudioShm));
            if (!m_shm) { CloseHandle(m_map); m_map = nullptr; return false; }
        }
        return m_shm->magic == 0x31414743 && m_shm->enabled == 1;
    }

    void Start() {
        if (m_thread.joinable()) return;
        m_quit = 0;
        m_cap = 48000 * 4;                       // 4 s ring, 8 channels
        m_ring.assign((size_t)m_cap * 8, 0);
        m_r = m_w = 0;
        m_primed = false; m_frac = 0.0; m_avg = 0.0; m_ratio = 1.0; m_underruns = m_resyncs = 0; m_statTick = 0; m_offSince = 0; m_lastTarget = 0; m_settleRef = 0; m_settleSince = 0; m_startedAt = GetTickCount64(); m_rendOk = false;
        if (m_fir.empty()) BuildFir();
        m_startTick = GetTickCount64();
        m_muteUntil = 0;
        m_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_thread = std::thread(&CaptureAudio::RenderLoop, this);
    }

    // Bounded: the render loop waits at most 100 ms at a time.
    void Stop() {
        if (!m_thread.joinable()) return;
        InterlockedExchange(&m_quit, 1);
        if (m_wake) SetEvent(m_wake);
        m_thread.join();
        if (m_wake) { CloseHandle(m_wake); m_wake = nullptr; }
        if (m_shm) { Pub(&m_shm->state, 0); Pub(&m_shm->active, 0); Pub(&m_shm->device, 0); Pub(&m_shm->outCh, 0); }
    }

    void SetFps(LONG num, LONG den) {
        if (num > 0 && den > 0) { InterlockedExchange(&m_fpsNum, num); InterlockedExchange(&m_fpsDen, den); }
    }

    // SDK callback thread: copy only, never block for long.
    void Push(const int32_t* in, long frames, int ch) {
        if (!in || frames <= 0 || (ch != 2 && ch != 8) || !m_thread.joinable()) return;
        bool sync = false;
        for (long f = 0; f < frames && !sync; f++) {
            const int32_t* s = in + (size_t)f * ch;
            for (int c = 0; c + 1 < ch; c += 2) {
                const uint32_t a = ((uint32_t)s[c] >> 16) & 0xFFFF, b = ((uint32_t)s[c + 1] >> 16) & 0xFFFF;
                if ((a == 0xF872 && b == 0x4E1F) || (a == 0x72F8 && b == 0x1F4E)) { sync = true; break; }
            }
        }
        const ULONGLONG now = GetTickCount64();
        DWORD mask = 0;
        for (long f = 0; f < frames; f += 4) {
            const int32_t* s = in + (size_t)f * ch;
            for (int c = 0; c < ch; c++) if ((s[c] >> 8) != 0 && (s[c] >> 8) != -1) mask |= 1u << c;   // above the noise floor
        }
        EnterCriticalSection(&m_cs);
        m_lastPush = now;
        m_mask |= mask;
        if (now - m_winStart >= 1000) {
            const bool bs = sync || now < m_muteUntil;
            if (m_shm) {
                Pub(&m_shm->active, bs ? 0 : Bits(m_mask));
                Pub(&m_shm->state, bs ? 2 : (m_mask ? 1 : 3));
            }
            m_mask = 0;
            m_winStart = now;
        }
        if (sync) {
            if (now >= m_muteUntil) m_logBitstream = 1;
            m_muteUntil = now + 2000;
            for (ULONGLONG i = m_r; i < m_w; i++) memset(&m_ring[(size_t)(i % m_cap) * 8], 0, 8 * sizeof(int32_t));
        }
        const bool mute = now < m_muteUntil || now < m_startTick + 300;
        if (!mute && m_wasMuted && m_muteUntil != 0) m_logPcm = 1;
        m_wasMuted = mute;
        if (m_w - m_r + (ULONGLONG)frames > (ULONGLONG)m_cap) m_r = m_w + frames - m_cap;   // full: drop the oldest
        for (long f = 0; f < frames; f++) {
            int32_t* d = &m_ring[(size_t)((m_w + f) % m_cap) * 8];
            if (mute) { memset(d, 0, 8 * sizeof(int32_t)); continue; }
            const int32_t* s = in + (size_t)f * ch;
            if (ch == 8) {   // HDMI (CEA-861) order FL FR LFE FC RL RR RLC RRC -> Windows FL FR FC LFE BL BR SL SR
                d[0] = s[0]; d[1] = s[1]; d[2] = s[3]; d[3] = s[2];
                d[4] = s[6]; d[5] = s[7]; d[6] = s[4]; d[7] = s[5];
            } else {
                d[0] = s[0]; d[1] = s[1]; d[2] = d[3] = d[4] = d[5] = d[6] = d[7] = 0;
            }
        }
        m_w += frames;
        m_pushes++;
        LeaveCriticalSection(&m_cs);
    }

private:
    CRITICAL_SECTION m_cs;
    std::vector<int32_t> m_ring;
    LONG m_cap = 0;
    ULONGLONG m_r = 0, m_w = 0;               // frames read / written (fill = w - r)
    // 2.193.0: adaptive resampling (card clock -> device clock)
    static const int kHalf = 16, kTaps = 32, kPhases = 256;
    std::vector<float> m_fir;                 // (kPhases + 1) x kTaps windowed-sinc table
    bool m_primed = false;
    double m_frac = 0.0, m_avg = 0.0, m_ratio = 1.0;
    unsigned m_underruns = 0, m_resyncs = 0;
    ULONGLONG m_offSince = 0;                // 2.194.0: since when the queue has been far off the target
    LONG m_lastTarget = 0;
    LONG m_settleRef = 0; ULONGLONG m_settleSince = 0, m_startedAt = 0;   // 2.195.0: start once the delay has settled
    bool m_rendOk = false;
    ULONGLONG m_statTick = 0;
    ULONGLONG m_startTick = 0, m_muteUntil = 0;
    bool m_wasMuted = true;
    LONG m_logBitstream = 0, m_logPcm = 0;
    int m_refusedLogs = 0;
    unsigned long long m_pushes = 0;
    volatile LONG m_quit = 0;
    volatile LONG m_fpsNum = 24000, m_fpsDen = 1001;
    HANDLE m_wake = nullptr;
    std::thread m_thread;
    HANDLE m_map = nullptr;
    CgCaptureAudioShm* m_shm = nullptr;
    ULONGLONG m_lastPush = 0, m_winStart = 0;
    DWORD m_mask = 0;
    void Pub(volatile LONG* f, LONG v) { if (m_shm) InterlockedExchange(f, v); }
    static LONG Bits(DWORD m) { LONG n = 0; while (m) { n += (LONG)(m & 1); m >>= 1; } return n; }
    void* m_logCtx = nullptr;
    LogFn m_logFn = nullptr;

    enum Kind { kInt32, kInt16, kFloat };

    volatile LONG m_outLate = 0;   // 2.199.7: output refills later than the buffer lasts
    float m_gain = 1.0f;           // 2.199.8: the fade on jumps and starts (0..1)
    bool m_jumpPending = false;    // 2.199.8: fading out; the jump comes when the fade reaches 0
    void Log(const char* fmt, ...) {
        char buf[512];
        va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
        if (m_logFn) m_logFn(m_logCtx, buf); else OutputDebugStringA(buf);
    }

    // 2.194.0: the renderer's block (Local\ClipGuard_laser_v1): [0] magic, [6] the picture's hold (look-ahead) in ms,
    // [16] the capture-to-screen time in this PC in ms (-1 when not capturing), [17] its tick.
    HANDLE m_lzMap = nullptr;
    const volatile LONG* m_lz = nullptr;
    bool RendererDelay(double& ms) {
        if (!m_lz) {
            if (!m_lzMap) m_lzMap = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\ClipGuard_laser_v1");
            if (!m_lzMap) return false;
            m_lz = (const volatile LONG*)MapViewOfFile(m_lzMap, FILE_MAP_READ, 0, 0, 128);
            if (!m_lz) { CloseHandle(m_lzMap); m_lzMap = nullptr; return false; }
        }
        if (m_lz[0] != 0x4C415352) return false;
        const LONG lat = m_lz[16], hold = m_lz[6];
        const DWORD age = GetTickCount() - (DWORD)m_lz[17];
        if (lat < 0 || lat > 1000 || hold < 0 || hold > 5000 || age > 1500) return false;   // 2.244.24: was 2000 (48 frames at 23.976 fps are 2002 ms)
        ms = (double)lat + (double)hold;
        return true;
    }

    // The sound's delay: the picture's whole time in this PC (the renderer's capture-to-screen time plus its
    // look-ahead hold), plus the lip sync from the player (trimMs: the same lip sync as files, plus RIFE's).
    // Without the renderer's figures: the look-ahead frames.
    LONG TargetFrames() {
        LONG la = 0, trim = 0;
        if (m_shm && m_shm->magic == 0x31414743) { la = m_shm->lookAhead; trim = m_shm->trimMs; }
        if (la < 0 || la > 48) la = 0;   // 2.244.24: was 24 (48 frames counted as 0: the sound at the 80 ms floor)
        // 2.261.0: the lip sync is used as the player sends it (anything past +-1000 ms was made 0: the player sends up to 1000 plus RIFE's time)
        const double fps = (double)m_fpsNum / (double)(m_fpsDen > 0 ? m_fpsDen : 1);
        double pic = 0.0;
        m_rendOk = RendererDelay(pic);
        if (!m_rendOk) pic = fps > 1.0 ? la * 1000.0 / fps : 0.0;
        double ms = pic + trim;
        if (ms < 80.0) ms = 80.0;              // floor: room for the card's packet cadence (one video frame of sound per packet)
        if (ms > 3500.0) ms = 3500.0;
        return (LONG)(ms * 48.0);
    }

    static GUID SubPcm()   { GUID g = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }; return g; }
    static GUID SubFloat() { GUID g = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } }; return g; }

    static WAVEFORMATEXTENSIBLE Fmt(int ch, int container, int valid, bool flt, DWORD mask) {
        WAVEFORMATEXTENSIBLE f = {};
        f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        f.Format.nChannels = (WORD)ch;
        f.Format.nSamplesPerSec = 48000;
        f.Format.wBitsPerSample = (WORD)container;
        f.Format.nBlockAlign = (WORD)(ch * container / 8);
        f.Format.nAvgBytesPerSec = 48000 * f.Format.nBlockAlign;
        f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        f.Samples.wValidBitsPerSample = (WORD)valid;
        f.dwChannelMask = mask;
        f.SubFormat = flt ? SubFloat() : SubPcm();
        return f;
    }

    // For each output channel, the ring channel(s) it plays. Ring: FL FR FC LFE BL BR SL SR.
    static void BuildMap(DWORD mask, int outCh, int map[8][2]) {
        static const DWORD bits[8] = { 0x1, 0x2, 0x4, 0x8, 0x10, 0x20, 0x200, 0x400 };
        const bool hasBack = (mask & 0x30) != 0, hasSide = (mask & 0x600) != 0;
        int o = 0;
        for (int b = 0; b < 32 && o < outCh && o < 8; b++) {
            const DWORD bit = 1u << b;
            if (!(mask & bit)) continue;
            map[o][0] = map[o][1] = -1;
            for (int r = 0; r < 8; r++) if (bits[r] == bit) map[o][0] = r;
            if (bit == 0x10 && !hasSide) map[o][1] = 6;   // 5.1 (back): side surrounds play there
            if (bit == 0x20 && !hasSide) map[o][1] = 7;
            if (bit == 0x200 && !hasBack) map[o][1] = 4;  // 5.1 (side): back surrounds play there
            if (bit == 0x400 && !hasBack) map[o][1] = 5;
            o++;
        }
        for (; o < 8; o++) map[o][0] = map[o][1] = -1;
        if (mask == 0) { map[0][0] = 0; map[0][1] = -1; if (outCh > 1) { map[1][0] = 1; map[1][1] = -1; } }
    }

    // weekend 17: a stereo device: the centre and the surrounds go into left and right at -3 dB (before: dropped, so speech was lost).
    // The bass channel is left out, as usual in a stereo mix. Sound with only left and right in it passes untouched. Where the sum is
    // too loud for the device the whole is turned down (within 1 ms, back over about half a second) instead of cut off. g: kept between calls.
    static void FoldStereo(int32_t* tmp, UINT32 n, double& g) {
        double peak = 0.0;
        for (UINT32 i = 0; i < n; i++) {
            const int32_t* s = tmp + (size_t)i * 8;
            const double l = fabs(s[0] + 0.70710678 * ((double)s[2] + s[4] + s[6])), r = fabs(s[1] + 0.70710678 * ((double)s[2] + s[5] + s[7]));
            if (l > peak) peak = l;
            if (r > peak) peak = r;
        }
        const double full = 2147483647.0, aim = peak > full ? full / peak : 1.0;
        for (UINT32 i = 0; i < n; i++) {
            if (g > aim) { g -= (1.0 - 0.1) / 48.0; if (g < aim) g = aim; }
            else if (g < aim) { g += 1.0 / 24000.0; if (g > aim) g = aim; }
            int32_t* s = tmp + (size_t)i * 8;
            if (g == 1.0 && !(s[2] | s[4] | s[5] | s[6] | s[7])) continue;
            double v[2] = { (s[0] + 0.70710678 * ((double)s[2] + s[4] + s[6])) * g, (s[1] + 0.70710678 * ((double)s[2] + s[5] + s[7])) * g };
            for (int c = 0; c < 2; c++) s[c] = (int32_t)lrint(v[c] > full ? full : (v[c] < -full ? -full : v[c]));
        }
    }

    static double I0(double x) {
        double sum = 1.0, t = 1.0;
        for (int k = 1; k < 40; k++) { t *= (x / (2.0 * k)) * (x / (2.0 * k)); sum += t; if (t < 1e-12 * sum) break; }
        return sum;
    }

    // Windowed sinc (Kaiser, beta 9, cutoff 21.6 kHz): for phase p (fraction p / kPhases), tap k plays ring frame r + k - 15.
    void BuildFir() {
        m_fir.assign((size_t)(kPhases + 1) * kTaps, 0.0f);
        const double pi = 3.14159265358979323846, fc = 0.9, beta = 9.0, i0b = I0(beta);
        for (int p = 0; p <= kPhases; p++) {
            const double f = (double)p / kPhases;
            double h[kTaps], sum = 0.0;
            for (int k = 0; k < kTaps; k++) {
                const double d = (double)(k - (kHalf - 1)) - f;            // distance from the output point, in frames
                const double x = pi * fc * d;
                const double sinc = fabs(d) < 1e-9 ? 1.0 : sin(x) / x;
                const double w = d / kHalf, win = fabs(w) >= 1.0 ? 0.0 : I0(beta * sqrt(1.0 - w * w)) / i0b;
                h[k] = fc * sinc * win; sum += h[k];
            }
            for (int k = 0; k < kTaps; k++) m_fir[(size_t)p * kTaps + k] = (float)(h[k] / sum);   // unity gain
        }
    }

    // Takes n frames for the device. The card and the device run on different clocks, so the read speed is adjusted by
    // a tiny fraction (at most 0.1%, inaudible) to hold the queue at the target delay; the sound is resampled, never cut.
    // The card delivers one video frame of sound per packet (about 42 ms at 24p), so the queue is averaged over seconds.
    void Take(int32_t* tmp, UINT32 n) {
        const LONG target = TargetFrames();
        const ULONGLONG now = GetTickCount64();
        int ev = 0;
        double ppm = 0.0, avgMs = 0.0;
        unsigned und = 0, rs = 0;
        bool stat = false;
        EnterCriticalSection(&m_cs);
        LONGLONG fill = (LONGLONG)(m_w - m_r);
        const LONGLONG need = (LONGLONG)(n * 1.002) + kHalf + 2;
        if (m_primed && fill < need) { m_primed = false; m_underruns++; ev = 1; }   // the card stopped or fell behind
        // 2.194.0: resampling only follows the clocks' slow drift. A large offset (a burst from the card after it
        // starts, a look-ahead or lip sync change) is put right at once: the averaged queue more than 40 ms off the
        // target for 1 s (or a target change of over 40 ms) -> late: skip ahead to the target; early: silence until
        // the queue has built up to it.
        if (m_primed) {
            const double off = m_avg - (double)target;
            const bool moved = m_lastTarget != 0 && (target - m_lastTarget > 1920 || m_lastTarget - target > 1920);
            bool fix = moved;
            if (!moved) {
                if (off <= 1920.0 && off >= -1920.0) m_offSince = 0;
                else if (m_offSince == 0) m_offSince = now;
                else if (now - m_offSince >= 1000) fix = true;
            }
            // 2.199.8: a jump cut the sound mid-wave (a pop or static at the receiver, e.g. when a film stops and the
            // look-ahead goes from 24 frames to none): the sound now fades out over 5 ms, jumps, and fades back in
            if (fix && !m_jumpPending) {
                m_offSince = 0; m_resyncs++;
                if (fill > (LONGLONG)target) { m_jumpPending = true; ev = 2; }
                else { m_primed = false; ev = 3; }
            }
            if (m_jumpPending && m_gain <= 0.0f) {
                m_jumpPending = false;
                if (fill > (LONGLONG)target) { m_r = m_w - (ULONGLONG)target; m_frac = 0.0; m_avg = target; fill = target; }
            }
        }
        m_lastTarget = target;
        // 2.195.0: the first start waits until the delay has settled: the renderer's figures there and the target
        // steady (within 10 ms) for 1.5 s, so the sound starts once at the right delay instead of skipping while the
        // renderer's look-ahead and its capture-to-screen time settle (2.196.0: no 5 s limit with the renderer's figures; 20 s safety). Without them: after 5 s.
        bool settled = true;
        if (!m_primed && m_resyncs == 0 && m_underruns == 0) {
            if (m_settleSince == 0 || target - m_settleRef > 480 || m_settleRef - target > 480) { m_settleRef = target; m_settleSince = now; }
            // 2.196.0: with the renderer's figures, as long as it takes to settle (safety: 20 s); without them, 5 s
            settled = m_rendOk ? (now - m_settleSince >= 1500 || now - m_startedAt >= 20000) : now - m_startedAt >= 5000;
        }
        if (!m_primed && settled && fill >= (LONGLONG)target && fill >= need) {  // start (or restart) at the target delay
            m_r = m_w - (ULONGLONG)target; m_frac = 0.0; m_avg = target; m_ratio = 1.0; fill = target; m_primed = true;
            m_gain = 0.0f; m_jumpPending = false;   // 2.199.8: fades in
            if (ev == 0) ev = 4;
        }
        if (!m_primed) {
            memset(tmp, 0, (size_t)n * 8 * sizeof(int32_t));
            m_gain = 0.0f; m_jumpPending = false;
        } else {
            const double a = (double)n / (48000.0 * 2.0);                         // 2 s average
            m_avg += ((double)fill - m_avg) * a;
            double r = 1.0 + 0.02 * (m_avg - (double)target) / 48000.0;           // 10 ms off -> 200 ppm
            if (r > 1.001) r = 1.001; else if (r < 0.999) r = 0.999;
            m_ratio = r;
            for (UINT32 i = 0; i < n; i++) {
                const double ph = m_frac * kPhases;
                const int p = (int)ph;
                const float t = (float)(ph - p);
                const float* h0 = &m_fir[(size_t)p * kTaps];
                const float* h1 = h0 + kTaps;
                double acc[8] = {};
                const ULONGLONG base = m_r - (kHalf - 1);
                for (int k = 0; k < kTaps; k++) {
                    const double h = h0[k] + (h1[k] - h0[k]) * t;
                    const int32_t* s = &m_ring[(size_t)((base + k) % m_cap) * 8];
                    for (int c = 0; c < 8; c++) acc[c] += h * s[c];
                }
                // 2.199.8: 5 ms ramps (240 samples): down before a jump, up after a jump or a start
                if (m_jumpPending) { m_gain -= 1.0f / 240.0f; if (m_gain < 0.0f) m_gain = 0.0f; }
                else if (m_gain < 1.0f) { m_gain += 1.0f / 240.0f; if (m_gain > 1.0f) m_gain = 1.0f; }
                const double g = m_gain;
                int32_t* d = tmp + (size_t)i * 8;
                for (int c = 0; c < 8; c++) {
                    double v = acc[c] * g;
                    if (v > 2147483647.0) v = 2147483647.0; else if (v < -2147483648.0) v = -2147483648.0;
                    d[c] = (int32_t)lrint(v);
                }
                m_frac += m_ratio;
                const double whole = floor(m_frac);
                m_r += (ULONGLONG)whole;
                m_frac -= whole;
            }
        }
        if (m_statTick == 0) m_statTick = now;
        if (m_primed && now - m_statTick >= 60000) {
            m_statTick = now; stat = true;
            ppm = (m_ratio - 1.0) * 1e6; avgMs = m_avg / 48.0;
        }
        und = m_underruns; rs = m_resyncs;
        if (m_shm && now - m_lastPush > 1500 && m_shm->state != 3) { Pub(&m_shm->state, 3); Pub(&m_shm->active, 0); }
        const LONG lb = m_logBitstream, lp = m_logPcm;
        m_logBitstream = m_logPcm = 0;
        LeaveCriticalSection(&m_cs);
        if (lb) Log("[CAPTURE AUDIO] bitstream (Dolby / DTS) on the card: muted (only PCM is played)");
        if (lp) Log("[CAPTURE AUDIO] PCM again: playing");
        if (ev == 1 && und <= 20) Log("[CAPTURE AUDIO] ran out of sound from the card (%u so far); silence until the delay builds up again", und);
        if (ev == 4) Log("[CAPTURE AUDIO] sound starts at the delay %.0f ms (%s)", target / 48.0, m_rendOk ? "picture's time from the renderer + lip sync" : "look-ahead + lip sync; no figures from the renderer");
        if (ev == 2 && rs <= 20) Log("[CAPTURE AUDIO] sound more than 40 ms late: jumped to the target delay %.0f ms (%u so far)", target / 48.0, rs);
        if (ev == 3 && rs <= 20) Log("[CAPTURE AUDIO] sound more than 40 ms early: building up to the target delay %.0f ms (%u so far)", target / 48.0, rs);
        if (stat) Log("[CAPTURE AUDIO] clock: speed %+.0f ppm, queue %.0f ms (target %.0f ms), ran out %u, jumps %u, output gaps %u",
                      ppm, avgMs, target / 48.0, und, rs, (unsigned)m_outLate);
    }

    void RenderLoop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        Log("[CAPTURE AUDIO] started (delay: look-ahead + Game audio delay)");
        int fails = 0;
        while (!m_quit) {
            const HRESULT hr = PlayOnce();
            if (m_quit) break;
            if (++fails <= 3) Log("[CAPTURE AUDIO] device stopped hr=0x%08X; trying again in 2 s", (unsigned)hr);
            for (int i = 0; i < 20 && !m_quit; i++) WaitForSingleObject(m_wake, 100);
        }
        Log("[CAPTURE AUDIO] stopped");
        CoUninitialize();
    }

    HRESULT PlayOnce() {
        IMMDeviceEnumerator* en = nullptr;
        IMMDevice* dev = nullptr;
        IAudioClient* ac = nullptr;
        IAudioRenderClient* rc = nullptr;
        HANDLE ev = nullptr;
        WAVEFORMATEX* mix = nullptr;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
        if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
        if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);

        WAVEFORMATEXTENSIBLE fmt = {};
        Kind kind = kInt32;
        int outCh = 0;
        bool exclusive = false;
        if (SUCCEEDED(hr)) {
            // weekend 17: 5.1 before stereo (18 Dec: Windows took 5.1 but not 7.1, so it fell to stereo and the centre was lost).
            // 7.1 (FL FR FC LFE BL BR SL SR), 5.1 with side or back surrounds (BuildMap adds the other pair to them), stereo.
            struct Try { int ch, cont, valid; Kind k; DWORD mask; } tries[] = {
                { 8, 32, 24, kInt32, 0x63F }, { 8, 32, 32, kInt32, 0x63F }, { 8, 16, 16, kInt16, 0x63F },
                { 6, 32, 24, kInt32, 0x60F }, { 6, 32, 32, kInt32, 0x60F }, { 6, 16, 16, kInt16, 0x60F },
                { 6, 32, 24, kInt32, 0x3F }, { 6, 32, 32, kInt32, 0x3F }, { 6, 16, 16, kInt16, 0x3F },
                { 2, 32, 24, kInt32, 0x3 }, { 2, 32, 32, kInt32, 0x3 }, { 2, 16, 16, kInt16, 0x3 } };
            for (const Try& t : tries) {
                WAVEFORMATEXTENSIBLE f = Fmt(t.ch, t.cont, t.valid, false, t.mask);
                if (ac->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, (WAVEFORMATEX*)&f, nullptr) == S_OK) {
                    fmt = f; kind = t.k; outCh = t.ch; exclusive = true; break;
                }
            }
        }
        if (SUCCEEDED(hr) && exclusive) {
            REFERENCE_TIME def = 0, mn = 0;
            ac->GetDevicePeriod(&def, &mn);
            if (def <= 0) def = 100000;
            hr = ac->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, def, def, (WAVEFORMATEX*)&fmt, nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                UINT32 nf = 0;
                ac->GetBufferSize(&nf);
                ac->Release(); ac = nullptr;
                def = (REFERENCE_TIME)(10000.0 * 1000.0 * nf / 48000.0 + 0.5);
                hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
                if (SUCCEEDED(hr)) hr = ac->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, def, def, (WAVEFORMATEX*)&fmt, nullptr);
            }
            if (FAILED(hr)) {   // in use, or refused: try shared
                if (++m_refusedLogs <= 3) Log("[CAPTURE AUDIO] exclusive %d ch refused hr=0x%08X; using shared mode", outCh, (unsigned)hr);
                if (ac) { ac->Release(); ac = nullptr; }
                exclusive = false;
                hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
            }
        }
        DWORD mask = exclusive ? fmt.dwChannelMask : 0;
        if (SUCCEEDED(hr) && !exclusive) {
            hr = ac->GetMixFormat(&mix);
            if (SUCCEEDED(hr)) {
                outCh = mix->nChannels;
                const WAVEFORMATEXTENSIBLE* x = (const WAVEFORMATEXTENSIBLE*)mix;
                const bool ext = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22;
                const bool flt = mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT || (ext && IsEqualGUID(x->SubFormat, SubFloat()));
                if (flt && mix->wBitsPerSample == 32) kind = kFloat;
                else if (mix->wBitsPerSample == 32) kind = kInt32;
                else if (mix->wBitsPerSample == 16) kind = kInt16;
                else hr = E_NOTIMPL;
                mask = ext ? x->dwChannelMask : (outCh == 2 ? 0x3 : 0);
                if (SUCCEEDED(hr)) hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0, mix, nullptr);
            }
        }
        UINT32 bufFrames = 0;
        if (SUCCEEDED(hr)) {
            ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            hr = ac->SetEventHandle(ev);
        }
        if (SUCCEEDED(hr)) hr = ac->GetBufferSize(&bufFrames);
        if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioRenderClient), (void**)&rc);

        int map[8][2];
        BuildMap(mask, outCh, map);
        std::vector<int32_t> tmp;
        double fold = 1.0;
        if (SUCCEEDED(hr)) {
            const int sr = exclusive ? 48000 : (mix ? (int)mix->nSamplesPerSec : 48000);
            if (sr != 48000) hr = E_NOTIMPL;   // the card is 48 kHz; Windows' own rate must match in shared mode
            else {
                Log("[CAPTURE AUDIO] playing on the default device: %s, %d ch, %s, buffer %u frames",
                    exclusive ? "exclusive" : "shared", outCh, kind == kFloat ? "float" : (kind == kInt16 ? "16-bit" : "32-bit"), (unsigned)bufFrames);
                tmp.assign((size_t)bufFrames * 8, 0);
                if (m_shm) { Pub(&m_shm->outCh, outCh); Pub(&m_shm->device, exclusive ? 1 : 2); }
                BYTE* p = nullptr;
                if (SUCCEEDED(rc->GetBuffer(bufFrames, &p))) rc->ReleaseBuffer(bufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
                hr = ac->Start();
            }
        }
        // 2.199.7: a refill later than the buffer lasts means the device ran dry: a click or static at the receiver.
        // Logged with its time (the first 30, then a count in the clock line), to match against what was heard.
        LARGE_INTEGER qf, qLast; QueryPerformanceFrequency(&qf); qLast.QuadPart = 0;
        const double bufMs = bufFrames * 1000.0 / 48000.0;
        while (SUCCEEDED(hr) && !m_quit) {
            HANDLE h[2] = { ev, m_wake };
            WaitForMultipleObjects(2, h, FALSE, 100);
            if (m_quit) break;
            {
                LARGE_INTEGER q; QueryPerformanceCounter(&q);
                if (qLast.QuadPart != 0 && qf.QuadPart > 0) {
                    const double gapMs = (double)(q.QuadPart - qLast.QuadPart) * 1000.0 / (double)qf.QuadPart;
                    if (gapMs > bufMs * 1.8 + 2.0) {
                        const unsigned nLate = (unsigned)InterlockedIncrement(&m_outLate);
                        if (nLate <= 30) Log("[CAPTURE AUDIO] output refilled %.1f ms after the last (buffer %.1f ms): the device likely ran dry, a gap of about %.0f ms (%u so far)",
                                             gapMs, bufMs, gapMs - bufMs, nLate);
                    }
                }
                qLast = q;
            }
            UINT32 n = bufFrames;
            if (!exclusive) {
                UINT32 pad = 0;
                hr = ac->GetCurrentPadding(&pad);
                if (FAILED(hr)) break;
                n = bufFrames - pad;
            }
            if (n == 0) continue;
            BYTE* p = nullptr;
            hr = rc->GetBuffer(n, &p);
            if (FAILED(hr)) break;
            Take(tmp.data(), n);
            if (outCh == 2) FoldStereo(tmp.data(), n, fold);
            for (UINT32 i = 0; i < n; i++) {
                const int32_t* s = tmp.data() + (size_t)i * 8;
                for (int c = 0; c < outCh; c++) {
                    int64_t v = 0;
                    if (c < 8) { if (map[c][0] >= 0) v += s[map[c][0]]; if (map[c][1] >= 0) v += s[map[c][1]]; }
                    if (v > INT32_MAX) v = INT32_MAX; else if (v < INT32_MIN) v = INT32_MIN;
                    const size_t k = (size_t)i * outCh + c;
                    if (kind == kInt32) ((int32_t*)p)[k] = (int32_t)v;
                    else if (kind == kInt16) ((int16_t*)p)[k] = (int16_t)(v >> 16);
                    else ((float*)p)[k] = (float)((double)v / 2147483648.0);
                }
            }
            hr = rc->ReleaseBuffer(n, 0);
        }
        if (m_shm) { Pub(&m_shm->device, 0); Pub(&m_shm->outCh, 0); }
        if (ac) ac->Stop();
        if (rc) rc->Release();
        if (ac) ac->Release();
        if (mix) CoTaskMemFree(mix);
        if (dev) dev->Release();
        if (en) en->Release();
        if (ev) CloseHandle(ev);
        return hr;
    }
};
