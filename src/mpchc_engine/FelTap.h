// ClipGuard 2.87.0 (Test only, private): Dolby Vision Profile 7 FEL tap.
//
// An in-place filter between LAV Splitter and LAV Video for HEVC. Packets go
// through untouched. The enhancement layer (NAL type 63 units: a 2-byte 7E 01
// header, then a complete HEVC NAL of the 1080p EL stream) is copied out,
// decoded on a worker thread with LAV's own libavcodec (already loaded by LAV
// Video) and the 10-bit pictures are written to the FEL ring, keyed by the
// packet's start time. The renderer (FelRing.h in the MPCVR fork) adds the
// residual. Keep the ring layout the same as the renderer's FelRing.h.
#pragma once

#include <streams.h>
#include <dvdmedia.h>
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <functional>
#include <algorithm>

namespace fel {

// ---- the ring (same layout as the renderer's FelRing.h) ----
constexpr uint32_t kMagic   = 0x314C4546;   // "FEL1"
constexpr uint32_t kVersion = 1;
constexpr uint32_t kSlots   = 32;
constexpr uint32_t kMaxW    = 1920, kMaxH = 1080;
constexpr size_t   kPlaneY  = size_t(kMaxW) * kMaxH * 2;
constexpr size_t   kPlaneC  = size_t(kMaxW / 2) * (kMaxH / 2) * 2;
constexpr size_t   kSlotBytes   = kPlaneY + 2 * kPlaneC;
constexpr size_t   kHeaderBytes = 4096;
constexpr size_t   kMapBytes    = kHeaderBytes + kSlots * kSlotBytes;

#pragma pack(push, 8)
struct Slot {
	volatile LONG seq;
	uint32_t w, h;
	uint32_t pad;
	int64_t  rt;
};
struct Ring {
	uint32_t magic, version;
	volatile LONG written;
	volatile LONG tick;
	volatile LONG wanted;
	volatile LONG elUnits;
	volatile LONG errors;
	volatile LONG state;
	volatile LONG wrongFormat;
	uint32_t reserved[7];
	Slot slot[kSlots];
};
#pragma pack(pop)
static_assert(sizeof(Ring) <= kHeaderBytes, "FEL ring header too big");

inline std::wstring MapName() { return L"Local\\ClipGuard_FEL_" + std::to_wstring(GetCurrentProcessId()); }
inline BYTE* SlotData(void* base, uint32_t i) { return (BYTE*)base + kHeaderBytes + size_t(i) * kSlotBytes; }

// ---- LAV's libavcodec, loaded by name (no headers: offsets below are for avcodec 63 / avutil 61, x64) ----
struct Av {
	using find_decoder_t   = const void* (__cdecl*)(int);
	using alloc_ctx_t      = void* (__cdecl*)(const void*);
	using open2_t          = int (__cdecl*)(void*, const void*, void**);
	using free_ctx_t       = void (__cdecl*)(void**);
	using send_packet_t    = int (__cdecl*)(void*, const void*);
	using receive_frame_t  = int (__cdecl*)(void*, void*);
	using flush_t          = void (__cdecl*)(void*);
	using pkt_alloc_t      = void* (__cdecl*)();
	using pkt_free_t       = void (__cdecl*)(void**);
	using new_packet_t     = int (__cdecl*)(void*, int);
	using pkt_unref_t      = void (__cdecl*)(void*);
	using version_t        = unsigned (__cdecl*)();
	using frame_alloc_t    = void* (__cdecl*)();
	using frame_free_t     = void (__cdecl*)(void**);
	using frame_unref_t    = void (__cdecl*)(void*);
	using opt_set_int_t    = int (__cdecl*)(void*, const char*, int64_t, int);

	find_decoder_t find_decoder = nullptr; alloc_ctx_t alloc_ctx = nullptr; open2_t open2 = nullptr;
	free_ctx_t free_ctx = nullptr; send_packet_t send_packet = nullptr; receive_frame_t receive_frame = nullptr;
	flush_t flush = nullptr; pkt_alloc_t pkt_alloc = nullptr; pkt_free_t pkt_free = nullptr;
	new_packet_t new_packet = nullptr; pkt_unref_t pkt_unref = nullptr; version_t avcodec_version = nullptr;
	version_t avutil_version = nullptr; frame_alloc_t frame_alloc = nullptr; frame_free_t frame_free = nullptr;
	frame_unref_t frame_unref = nullptr; opt_set_int_t opt_set_int = nullptr;

	static constexpr int kCodecHevc = 172;
	static constexpr int kFmt420P10 = 62;
	static constexpr int kErrEagain = -11;   // AVERROR(EAGAIN) on Windows (EAGAIN = 11)
	// AVFrame / AVPacket offsets (FFmpeg master, avcodec 63 / avutil 61)
	static constexpr size_t kFrameData = 0, kFrameLinesize = 64, kFrameW = 104, kFrameH = 108, kFrameFmt = 116, kFramePts = 136;
	static constexpr size_t kPktPts = 8, kPktDts = 16, kPktData = 24, kPktSize = 32;

	std::string why;   // why it could not load

	bool Load()
	{
		HMODULE c = GetModuleHandleW(L"avcodec-lav-63.dll");
		HMODULE u = GetModuleHandleW(L"avutil-lav-61.dll");
		if (!c || !u) {
			// LAV Video loads them; if not, from the folder LAVVideo.ax came from
			wchar_t path[MAX_PATH] = {};
			HMODULE lv = GetModuleHandleW(L"LAVVideo.ax");
			if (lv && GetModuleFileNameW(lv, path, MAX_PATH)) {
				std::wstring dir(path);
				dir = dir.substr(0, dir.find_last_of(L"\\/") + 1);
				if (!u) u = LoadLibraryExW((dir + L"avutil-lav-61.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				if (!c) c = LoadLibraryExW((dir + L"avcodec-lav-63.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			}
		}
		if (!c || !u) { why = "avcodec-lav-63 / avutil-lav-61 not found"; return false; }
#define FEL_GET(m, f, n) f = (decltype(f))GetProcAddress(m, n); if (!f) { why = std::string("missing ") + n; return false; }
		FEL_GET(c, find_decoder, "avcodec_find_decoder");
		FEL_GET(c, alloc_ctx, "avcodec_alloc_context3");
		FEL_GET(c, open2, "avcodec_open2");
		FEL_GET(c, free_ctx, "avcodec_free_context");
		FEL_GET(c, send_packet, "avcodec_send_packet");
		FEL_GET(c, receive_frame, "avcodec_receive_frame");
		FEL_GET(c, flush, "avcodec_flush_buffers");
		FEL_GET(c, pkt_alloc, "av_packet_alloc");
		FEL_GET(c, pkt_free, "av_packet_free");
		FEL_GET(c, new_packet, "av_new_packet");
		FEL_GET(c, pkt_unref, "av_packet_unref");
		FEL_GET(c, avcodec_version, "avcodec_version");
		FEL_GET(u, avutil_version, "avutil_version");
		FEL_GET(u, frame_alloc, "av_frame_alloc");
		FEL_GET(u, frame_free, "av_frame_free");
		FEL_GET(u, frame_unref, "av_frame_unref");
		FEL_GET(u, opt_set_int, "av_opt_set_int");
#undef FEL_GET
		const unsigned vc = avcodec_version() >> 16, vu = avutil_version() >> 16;
		if (vc != 63 || vu != 61) { why = "avcodec " + std::to_string(vc) + " / avutil " + std::to_string(vu) + " (need 63 / 61)"; return false; }
		return true;
	}
};

} // namespace fel

// {6B1E2C9A-3F57-4E1B-9C44-F31C6E0A7D21}
static const GUID CLSID_ClipGuardFelTap = { 0x6b1e2c9a, 0x3f57, 0x4e1b, { 0x9c, 0x44, 0xf3, 0x1c, 0x6e, 0x0a, 0x7d, 0x21 } };

class CFelTap : public CTransInPlaceFilter
{
public:
	using LogFn = std::function<void(const std::string&)>;

	CFelTap(HRESULT* phr, LogFn log)
		: CTransInPlaceFilter(L"ClipGuard FEL tap", nullptr, CLSID_ClipGuardFelTap, phr, false)
		, m_log(std::move(log)) {}

	~CFelTap() override
	{
		StopWorker();
		DropHeld();
		if (m_ring) UnmapViewOfFile(m_ring);
		if (m_map) CloseHandle(m_map);
	}

	static bool IsHevc(const CMediaType* mt)
	{
		if (!mt || mt->majortype != MEDIATYPE_Video) return false;
		const GUID& s = mt->subtype;
		if (s.Data2 != 0x0000 || s.Data3 != 0x0010) return false;
		switch (s.Data1) {
		case 0x43564548: // HEVC
		case 0x31435648: // HVC1
		case 0x31637668: // hvc1
		case 0x31766568: // hev1
		case 0x35363248: // H265
		case 0x35363268: // h265
			return true;
		}
		return false;
	}

	HRESULT CheckInputType(const CMediaType* mt) override { return IsHevc(mt) ? S_OK : VFW_E_TYPE_NOT_ACCEPTED; }

	HRESULT SetMediaType(PIN_DIRECTION dir, const CMediaType* mt) override
	{
		if (dir == PINDIR_INPUT) ReadFormat(mt);
		return CTransInPlaceFilter::SetMediaType(dir, mt);
	}

	HRESULT Transform(IMediaSample* s) override
	{
		BYTE* p = nullptr;
		if (FAILED(s->GetPointer(&p)) || !p) return S_OK;
		const long n = s->GetActualDataLength();
		if (n <= 0) return S_OK;
		REFERENCE_TIME rs = INT64_MIN, re = 0;
		if (FAILED(s->GetTime(&rs, &re))) rs = INT64_MIN;
		std::vector<uint8_t> au;
		ExtractEl(p, (size_t)n, au);
		if (au.empty()) return S_OK;
		if (!m_elSeen) {
			m_elSeen = true;
			Log("enhancement layer found: LAV Video gets the packets " + std::to_string(m_holdN) + " behind");
		}
		if (m_loggedIn < 3) {   // 2.87.2: the packet times, to compare with the renderer's frames
			m_loggedIn++;
			Log("EL packet " + std::to_string(m_loggedIn) + ": time " + (rs == INT64_MIN ? std::string("none") : std::to_string(rs / 10000) + " ms (" + std::to_string(rs) + ")"));
		}
		Enqueue(std::move(au), rs);
		return S_OK;
	}

	// 2.87.4: packets reach LAV Video some packets after the EL decoder has them, so
	// the EL picture (frame threads put it behind) is ready when the renderer gets the
	// frame. 2.87.5: the decoder uses every core (up to 16 threads) and the hold is the
	// thread count + 4; it starts only once the file has shown an enhancement layer.
	static int ElThreads()
	{
		const DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
		return (int)std::max<DWORD>(2, std::min<DWORD>(16, n ? n : 4));
	}
	const size_t m_holdN = (size_t)ElThreads() + 4;
	bool m_elSeen = false;

	HRESULT Receive(IMediaSample* s) override
	{
		AM_SAMPLE2_PROPERTIES* const props = m_pInput->SampleProps();
		if (props->dwStreamId != AM_STREAM_MEDIA || UsingDifferentAllocators()) {
			return CTransInPlaceFilter::Receive(s);   // (as before: no hold)
		}
		Transform(s);
		if (!m_elSeen) {
			DeliverHeld(0);   // (nothing is held before the first EL unit)
			return m_pOutput->Deliver(s);
		}
		s->AddRef();
		{
			std::lock_guard<std::mutex> lk(m_holdMx);
			m_held.push_back(s);
		}
		return DeliverHeld(m_holdN);
	}

	HRESULT EndOfStream() override
	{
		EnqueueEnd();   // weekend 46: the EL decoder gives up its last pictures (12 frames at a film's end went without)
		DeliverHeld(0);
		return CTransInPlaceFilter::EndOfStream();
	}

	HRESULT BeginFlush() override
	{
		HRESULT hr = CTransInPlaceFilter::BeginFlush();
		DropHeld();
		return hr;
	}

	HRESULT StartStreaming() override { StartWorker(); return CTransInPlaceFilter::StartStreaming(); }
	HRESULT StopStreaming() override { StopWorker(); DropHeld(); return CTransInPlaceFilter::StopStreaming(); }
	HRESULT EndFlush() override { Flush(); return CTransInPlaceFilter::EndFlush(); }
	HRESULT NewSegment(REFERENCE_TIME tStart, REFERENCE_TIME tStop, double dRate) override
	{
		Flush();
		return CTransInPlaceFilter::NewSegment(tStart, tStop, dRate);
	}

private:
	struct Item { std::vector<uint8_t> au; int64_t rt; unsigned gen; bool end = false; };

	std::mutex m_holdMx;
	std::deque<IMediaSample*> m_held;   // 2.87.4: delivered kHold packets late

	HRESULT DeliverHeld(size_t keep)
	{
		HRESULT hr = S_OK;
		for (;;) {
			IMediaSample* o = nullptr;
			{
				std::lock_guard<std::mutex> lk(m_holdMx);
				if (m_held.size() <= keep) break;
				o = m_held.front();
				m_held.pop_front();
			}
			if (SUCCEEDED(hr)) hr = m_pOutput->Deliver(o);
			o->Release();
		}
		return hr;
	}

	void DropHeld()
	{
		std::deque<IMediaSample*> d;
		{
			std::lock_guard<std::mutex> lk(m_holdMx);
			d.swap(m_held);
		}
		for (IMediaSample* o : d) o->Release();
	}

	LogFn m_log;
	int m_nalLen = 0;                    // 1..4: length-prefixed (MKV/MP4), 0: Annex B
	std::vector<uint8_t> m_extraEl;      // EL parameter sets from the hvcC, if any
	std::mutex m_mx;
	std::condition_variable m_cv;
	std::deque<Item> m_q;
	unsigned m_gen = 0;
	bool m_quit = false;
	std::thread m_thread;
	HANDLE m_map = nullptr;
	fel::Ring* m_ring = nullptr;
	std::atomic<long> m_dropped{ 0 };
	int m_loggedIn = 0;   // 2.87.2

	void Log(const std::string& s) { if (m_log) m_log("[FEL] " + s); }

	static void AppendNal(std::vector<uint8_t>& out, const uint8_t* nal, size_t len)
	{
		// a type 63 unit: 7E 01 + an EL NAL; anything else is the base layer
		if (len < 4 || ((nal[0] >> 1) & 0x3F) != 63) return;
		static const uint8_t sc[4] = { 0, 0, 0, 1 };
		out.insert(out.end(), sc, sc + 4);
		out.insert(out.end(), nal + 2, nal + len);
	}

	void ExtractEl(const uint8_t* p, size_t n, std::vector<uint8_t>& out)
	{
		if (m_nalLen >= 1 && m_nalLen <= 4) {
			size_t i = 0;
			while (i + m_nalLen <= n) {
				size_t len = 0;
				for (int k = 0; k < m_nalLen; k++) len = (len << 8) | p[i + k];
				i += m_nalLen;
				if (len == 0 || len > n - i) break;
				AppendNal(out, p + i, len);
				i += len;
			}
		} else {
			// Annex B
			size_t i = 0, start = SIZE_MAX;
			auto flush = [&](size_t end) {
				if (start != SIZE_MAX && end > start) {
					size_t e = end;
					while (e > start && p[e - 1] == 0) e--;   // trailing zero of the next start code
					AppendNal(out, p + start, e - start);
				}
			};
			while (i + 3 <= n) {
				if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
					flush(i);
					i += 3;
					start = i;
				} else {
					i++;
				}
			}
			flush(n);
		}
	}

	void ReadFormat(const CMediaType* mt)
	{
		m_nalLen = 0;
		m_extraEl.clear();
		if (mt->formattype != FORMAT_MPEG2Video || mt->cbFormat < sizeof(MPEG2VIDEOINFO)) return;
		const MPEG2VIDEOINFO* vi = (const MPEG2VIDEOINFO*)mt->pbFormat;
		if (vi->dwFlags >= 1 && vi->dwFlags <= 4) m_nalLen = (int)vi->dwFlags;
		const uint8_t* x = (const uint8_t*)vi->dwSequenceHeader;
		size_t xn = vi->cbSequenceHeader;
		if (offsetof(MPEG2VIDEOINFO, dwSequenceHeader) + xn > mt->cbFormat) return;
		// hvcC: 22 bytes of header, numOfArrays, then {type, count(2), {len(2), nal}...}
		if (xn > 23 && x[0] == 1) {
			size_t i = 23;
			const int arrays = x[22];
			for (int a = 0; a < arrays && i + 3 <= xn; a++) {
				const int count = (x[i + 1] << 8) | x[i + 2];
				i += 3;
				for (int k = 0; k < count && i + 2 <= xn; k++) {
					const size_t len = (size_t(x[i]) << 8) | x[i + 1];
					i += 2;
					if (i + len > xn) return;
					AppendNal(m_extraEl, x + i, len);
					i += len;
				}
			}
		}
		Log("input: " + std::string(m_nalLen ? "length-prefixed " + std::to_string(m_nalLen) : std::string("Annex B"))
			+ ", EL parameter sets in hvcC: " + std::to_string(m_extraEl.size()) + " bytes");
	}

	void Enqueue(std::vector<uint8_t>&& au, int64_t rt)
	{
		std::lock_guard<std::mutex> lk(m_mx);
		if (!m_thread.joinable()) return;
		if (m_q.size() >= 96) { m_q.pop_front(); m_dropped++; }
		m_q.push_back({ std::move(au), rt, m_gen });
		m_cv.notify_one();
	}

	void EnqueueEnd()
	{
		std::lock_guard<std::mutex> lk(m_mx);
		if (!m_thread.joinable()) return;
		m_q.push_back({ {}, INT64_MIN, m_gen, true });
		m_cv.notify_one();
	}

	void Flush()
	{
		std::lock_guard<std::mutex> lk(m_mx);
		m_q.clear();
		m_gen++;
	}

	void StartWorker()
	{
		std::lock_guard<std::mutex> lk(m_mx);
		if (m_thread.joinable()) return;
		m_quit = false;
		m_q.clear();
		m_thread = std::thread([this] { Worker(); });
	}

	void StopWorker()
	{
		{
			std::lock_guard<std::mutex> lk(m_mx);
			m_quit = true;
			m_cv.notify_all();
		}
		if (m_thread.joinable()) m_thread.join();
		std::lock_guard<std::mutex> lk(m_mx);
		m_q.clear();
	}

	bool OpenRing()
	{
		if (m_ring) return true;
		const std::wstring name = fel::MapName();
		const ULONGLONG sz = fel::kMapBytes;
		m_map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, (DWORD)(sz >> 32), (DWORD)sz, name.c_str());
		if (!m_map) { Log("ring: CreateFileMapping failed " + std::to_string(GetLastError())); return false; }
		const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
		m_ring = (fel::Ring*)MapViewOfFile(m_map, FILE_MAP_ALL_ACCESS, 0, 0, fel::kMapBytes);
		if (!m_ring) { Log("ring: MapViewOfFile failed"); CloseHandle(m_map); m_map = nullptr; return false; }
		if (!existed || m_ring->magic != fel::kMagic) {
			memset(m_ring, 0, fel::kHeaderBytes);
			m_ring->version = fel::kVersion;
			m_ring->wanted = 1;
			MemoryBarrier();
			m_ring->magic = fel::kMagic;
		}
		m_ring->state = 0;
		Log("ring ready (" + std::to_string(fel::kSlots) + " pictures)");
		return true;
	}

	void Worker()
	{
		fel::Av av;
		void* ctx = nullptr;
		void* pkt = nullptr;
		void* frm = nullptr;
		bool tried = false, ok = false, wantedPrev = true, logged = false, loggedNoPts = false, drained = false;
		unsigned gen = 0;
		long frames = 0, errs = 0;
		uint32_t next = 0;

		auto Open = [&]() -> bool {
			if (!av.Load()) { Log("no EL decoder: " + av.why); return false; }
			const void* codec = av.find_decoder(fel::Av::kCodecHevc);
			if (!codec) { Log("no HEVC decoder in avcodec"); return false; }
			ctx = av.alloc_ctx(codec);
			if (!ctx) return false;
			av.opt_set_int(ctx, "threads", ElThreads(), 0);   // 2.87.5: every core (2.87.4: 4); the hold covers the delay
			if (av.open2(ctx, codec, nullptr) < 0) { Log("avcodec_open2 failed"); av.free_ctx(&ctx); return false; }
			pkt = av.pkt_alloc();
			frm = av.frame_alloc();
			Log("EL decoder open (libavcodec HEVC, " + std::to_string(ElThreads()) + " threads)");
			return pkt && frm;
		};

		auto Send = [&](const std::vector<uint8_t>& data, int64_t rt) {
			if (av.new_packet(pkt, (int)data.size()) < 0) return;
			uint8_t* d = *(uint8_t**)((uint8_t*)pkt + fel::Av::kPktData);
			memcpy(d, data.data(), data.size());
			if (rt != INT64_MIN) *(int64_t*)((uint8_t*)pkt + fel::Av::kPktPts) = rt;
			int r = av.send_packet(ctx, pkt);
			av.pkt_unref(pkt);
			if (r < 0 && r != fel::Av::kErrEagain) { errs++; InterlockedIncrement(&m_ring->errors); }
		};

		auto Receive = [&]() {
			for (;;) {
				int r = av.receive_frame(ctx, frm);
				if (r < 0) break;
				uint8_t* f = (uint8_t*)frm;
				const int w = *(int*)(f + fel::Av::kFrameW), h = *(int*)(f + fel::Av::kFrameH);
				const int fmt = *(int*)(f + fel::Av::kFrameFmt);
				const int64_t pts = *(int64_t*)(f + fel::Av::kFramePts);
				uint8_t** data = (uint8_t**)(f + fel::Av::kFrameData);
				const int* ls = (const int*)(f + fel::Av::kFrameLinesize);
				if (fmt != fel::Av::kFmt420P10 || w <= 0 || h <= 0 || w > (int)fel::kMaxW || h > (int)fel::kMaxH || (w & 1) || (h & 1)) {
					InterlockedIncrement(&m_ring->wrongFormat);
					if (!logged) { logged = true; Log("EL picture not used: format " + std::to_string(fmt) + " " + std::to_string(w) + "x" + std::to_string(h)); }
				} else if (pts == INT64_MIN) {
					if (!loggedNoPts) { loggedNoPts = true; Log("EL picture without a time (not used)"); }
				} else {
					fel::Slot& sl = m_ring->slot[next];
					BYTE* dst = fel::SlotData(m_ring, next);
					next = (next + 1) % fel::kSlots;
					InterlockedIncrement(&sl.seq);   // odd: writing
					sl.rt = INT64_MIN;
					for (int p = 0; p < 3; p++) {
						const int pw = p ? w / 2 : w, ph = p ? h / 2 : h;
						for (int y = 0; y < ph; y++) {
							memcpy(dst, data[p] + size_t(y) * ls[p], size_t(pw) * 2);
							dst += size_t(pw) * 2;
						}
					}
					sl.w = (uint32_t)w;
					sl.h = (uint32_t)h;
					sl.rt = pts;
					MemoryBarrier();
					InterlockedIncrement(&sl.seq);   // even: ready
					InterlockedIncrement(&m_ring->written);
					InterlockedExchange(&m_ring->tick, (LONG)GetTickCount());
					if (++frames == 1) Log("first EL picture " + std::to_string(w) + "x" + std::to_string(h));
					if (frames <= 3) Log("EL picture " + std::to_string(frames) + ": time " + std::to_string(pts / 10000) + " ms (" + std::to_string(pts) + ")");
				}
				av.frame_unref(frm);
			}
		};

		for (;;) {
			Item it;
			{
				std::unique_lock<std::mutex> lk(m_mx);
				m_cv.wait(lk, [&] { return m_quit || !m_q.empty(); });
				if (m_quit) break;
				it = std::move(m_q.front());
				m_q.pop_front();
			}
			if (it.end) {   // weekend 46: no more packets: everything still inside comes out; the decoder takes new ones only after a flush
				if (ok && wantedPrev && it.gen == gen) { av.send_packet(ctx, nullptr); Receive(); drained = true; }
				continue;
			}
			if (!m_ring && !OpenRing()) continue;
			InterlockedIncrement(&m_ring->elUnits);
			const bool wanted = m_ring->wanted != 0;
			if (!wanted) { wantedPrev = false; continue; }
			if (!tried) {
				tried = true;
				ok = Open();
				m_ring->state = ok ? 1 : -1;
				if (ok && !m_extraEl.empty()) Send(m_extraEl, INT64_MIN);
				gen = it.gen;
			}
			if (!ok) continue;
			if (it.gen != gen || !wantedPrev || drained) {
				av.flush(ctx);
				gen = it.gen;
				drained = false;
			}
			wantedPrev = true;
			Send(it.au, it.rt);
			Receive();
		}

		if (frm) av.frame_free(&frm);
		if (pkt) av.pkt_free(&pkt);
		if (ctx) av.free_ctx(&ctx);
		if (tried) Log("EL decoder closed: " + std::to_string(frames) + " pictures, " + std::to_string(errs) + " errors, "
			+ std::to_string(m_dropped.load()) + " dropped");
	}
};
