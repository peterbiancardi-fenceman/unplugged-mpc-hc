// cg_dv_capture.h -- ClipGuard 2.122.0: the Dolby Vision RGB tunnel ("TV-led" Dolby Vision)
// on the DeckLink capture path. GPL-3.0, like the rest of the engine.
//
// The card is asked for 10-bit RGB (r210) when the signal is RGB and the tunnel is switched
// on. Each r210 frame goes through dv_tunnel::decoder (from ezcapture, GPL-3.0, which follows
// billslack2/videoprocessor):
//   * not locked (ordinary RGB): converted to P210 YCbCr here (BT.709, limited range), so a
//     plain RGB source still shows;
//   * locked with usable metadata: unpacked to 12-bit IPT-PQ 4:2:2 in P210 (12-bit value in
//     the top bits) and the frame carries the Dolby Vision metadata for the renderer;
//   * locked without usable metadata: black, never the raw RGB.
//
// Portable (no Windows types) so it can be tested off the card.
#pragma once

#include <cstdint>
#include <cstddef>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>
#include <vector>
#include "dv_tunnel.h"

namespace cg_dv
{
    // r210: big-endian 32-bit words, 10-bit R, G, B in bits 29-20, 19-10, 9-0. Treated as full
    // range (0-1023). Output P210: Y plane (w*h uint16) then interleaved CbCr (w*h uint16),
    // 10-bit values in the top bits, BT.709 limited range.
    // 2.128.8: rows [row0, row1) only (all rows by default), so bands can run on several cores.
    inline void R210ToP210(const uint8_t* src, ptrdiff_t srcStride, uint8_t* dst, size_t dstBytes,
                           uint32_t w, uint32_t h, uint32_t row0 = 0, uint32_t row1 = 0xFFFFFFFFu)
    {
        if (dstBytes < (size_t)w * h * 4 || (w & 1)) return;
        uint16_t* const dstY = reinterpret_cast<uint16_t*>(dst);
        uint16_t* const dstUV = dstY + (size_t)w * h;
        // BT.709 RGB (0-1) -> Y' 64-940, Cb/Cr 64-960 centred on 512, in 1/65536 steps.
        const int kyr = (int)(0.2126 * 876 * 65536 / 1023.0 + 0.5), kyg = (int)(0.7152 * 876 * 65536 / 1023.0 + 0.5),
                  kyb = (int)(0.0722 * 876 * 65536 / 1023.0 + 0.5);
        const int kur = (int)(-0.1146 * 896 * 65536 / 1023.0 - 0.5), kug = (int)(-0.3854 * 896 * 65536 / 1023.0 - 0.5),
                  kub = (int)(0.5 * 896 * 65536 / 1023.0 + 0.5);
        const int kvr = (int)(0.5 * 896 * 65536 / 1023.0 + 0.5), kvg = (int)(-0.4542 * 896 * 65536 / 1023.0 - 0.5),
                  kvb = (int)(-0.0458 * 896 * 65536 / 1023.0 - 0.5);
        if (row1 > h) row1 = h;
        for (uint32_t row = row0; row < row1; ++row) {
            const uint8_t* in = src + (ptrdiff_t)row * srcStride;
            uint16_t* y = dstY + (size_t)row * w;
            uint16_t* uv = dstUV + (size_t)row * w;
            for (uint32_t x = 0; x < w; x += 2) {
                int r[2], g[2], b[2];
                for (int k = 0; k < 2; ++k) {
                    const uint32_t v = dv_tunnel::detail::be32(in + (size_t)(x + k) * 4);
                    r[k] = (int)(v >> 20 & 0x3FF); g[k] = (int)(v >> 10 & 0x3FF); b[k] = (int)(v & 0x3FF);
                    int yy = 64 + ((kyr * r[k] + kyg * g[k] + kyb * b[k] + 32768) >> 16);
                    yy = yy < 0 ? 0 : (yy > 1023 ? 1023 : yy);
                    y[x + k] = (uint16_t)(yy << 6);
                }
                const int ar = (r[0] + r[1] + 1) >> 1, ag = (g[0] + g[1] + 1) >> 1, ab = (b[0] + b[1] + 1) >> 1;
                int cb = 512 + ((kur * ar + kug * ag + kub * ab + 32768) >> 16);
                int cr = 512 + ((kvr * ar + kvg * ag + kvb * ab + 32768) >> 16);
                cb = cb < 0 ? 0 : (cb > 1023 ? 1023 : cb);
                cr = cr < 0 ? 0 : (cr > 1023 ? 1023 : cr);
                uv[x] = (uint16_t)(cb << 6);
                uv[x + 1] = (uint16_t)(cr << 6);
            }
        }
    }

    enum class FrameKind { Rgb, DolbyVision, Black };

    // 2.128.8: a small set of worker threads that split a frame into bands of rows. The
    // calling thread does the first band and returns when every band is done. The 4K
    // conversion took 15-24 ms on one core, enough to miss a refresh now and then.
    class RowPool
    {
    public:
        explicit RowPool(unsigned bands) : m_bands(bands < 1 ? 1 : bands)
        {
            for (unsigned i = 1; i < m_bands; ++i) m_workers.emplace_back([this, i] { Worker(i); });
        }
        ~RowPool()
        {
            { std::lock_guard<std::mutex> lk(m_mx); m_stop = true; }
            m_cv.notify_all();
            for (auto& t : m_workers) if (t.joinable()) t.join();
        }
        RowPool(const RowPool&) = delete;
        RowPool& operator=(const RowPool&) = delete;

        // fn(row0, row1) for each band of rows of a frame h rows high.
        void Run(uint32_t h, const std::function<void(uint32_t, uint32_t)>& fn)
        {
            if (m_bands == 1 || m_workers.size() + 1 != m_bands) { fn(0, h); return; }
            {
                std::lock_guard<std::mutex> lk(m_mx);
                m_fn = &fn; m_h = h; m_pending = m_bands - 1; ++m_gen;
            }
            m_cv.notify_all();
            fn(0, Edge(h, 1));
            std::unique_lock<std::mutex> lk(m_mx);
            m_done.wait(lk, [this] { return m_pending == 0; });
            m_fn = nullptr;
        }

    private:
        uint32_t Edge(uint32_t h, unsigned band) const { return (uint32_t)((uint64_t)h * band / m_bands); }
        void Worker(unsigned band)
        {
            uint64_t seen = 0;
            for (;;) {
                const std::function<void(uint32_t, uint32_t)>* fn;
                uint32_t h;
                {
                    std::unique_lock<std::mutex> lk(m_mx);
                    m_cv.wait(lk, [&] { return m_stop || m_gen != seen; });
                    if (m_stop) return;
                    seen = m_gen; fn = m_fn; h = m_h;
                }
                if (fn) (*fn)(Edge(h, band), Edge(h, band + 1));
                {
                    std::lock_guard<std::mutex> lk(m_mx);
                    if (--m_pending == 0) m_done.notify_one();
                }
            }
        }
        const unsigned m_bands;
        std::vector<std::thread> m_workers;
        std::mutex m_mx;
        std::condition_variable m_cv, m_done;
        const std::function<void(uint32_t, uint32_t)>* m_fn = nullptr;
        uint32_t m_h = 0;
        unsigned m_pending = 0;
        uint64_t m_gen = 0;
        bool m_stop = false;
    };

    // One per capture session. Process() is called for every r210 frame, in order.
    struct Tunnel
    {
        dv_tunnel::decoder dec;
        uint64_t counter = 0;
        RowPool pool{4};   // 2.128.8: the frame in 4 bands at once

        void reset() { dec.reset(); counter = 0; }

        FrameKind Process(const uint8_t* src, ptrdiff_t srcStride, uint8_t* dst, size_t dstBytes,
                          uint32_t w, uint32_t h)
        {
            if (dstBytes < (size_t)w * h * 4) return FrameKind::Rgb;
            dec.process(src, srcStride, w, h, ++counter, dv_tunnel::pixel_layout::R210_HIGH8);
            uint8_t* const dstY = dst;
            uint8_t* const dstUV = dst + (size_t)w * h * 2;
            if (!dec.locked()) {
                pool.Run(h, [&](uint32_t r0, uint32_t r1) { R210ToP210(src, srcStride, dst, dstBytes, w, h, r0, r1); });
                return FrameKind::Rgb;
            }
            if (dec.render()) {
                const dv_tunnel::pixel_layout lay = dec.layout();
                const size_t ds = (size_t)w * 2;
                pool.Run(h, [&](uint32_t r0, uint32_t r1) {
                    if (r1 > r0)
                        dv_tunnel::unpack(lay, dv_tunnel::row_start(src, srcStride, r0), srcStride,
                                          dstY + r0 * ds, dstUV + r0 * ds, ds, w, r1 - r0);
                });
                return FrameKind::DolbyVision;
            }
            dv_tunnel::fill_black(dstY, dstUV, (size_t)w * 2, w, h);
            return FrameKind::Black;
        }
    };
}
