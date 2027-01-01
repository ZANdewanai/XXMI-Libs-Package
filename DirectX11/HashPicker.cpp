#include "HashPicker.h"

#include "HackerContext.h"
#include "ResourceHash.h"
#include "IniHandler.h"
#include "Input.h"
#include "globals.h"
#include "log.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <iomanip>
#include <string>
#include <set>
#include <tuple>

namespace HashPicker
{
	int g_box_size = 9;
	bool g_skip_fullscreen = true;
	bool g_any_rt = false;
	bool g_highlight_selected = true;
	bool g_flip_y = true;

	namespace
	{
		enum class State
		{
			Idle,
			CaptureRequested,
			Capturing,
			Polling,
			Ready
		};

		struct PendingEntry
		{
			PickedDrawInfo info;
			ID3D11Query* query = nullptr;
			bool resolved = false;
		};

		CRITICAL_SECTION g_lock;
		bool g_lock_init = false;

		State g_state = State::Idle;
		std::atomic<bool> g_capturing{ false };

		int g_pick_x = -1;
		int g_pick_y = -1;
		int g_last_client_x = -1;
		int g_last_client_y = -1;
		constexpr int kSameSpotRadiusSq = 12 * 12;
		UINT g_bb_width = 0;
		UINT g_bb_height = 0;
		uint64_t g_draw_counter = 0;
		int g_poll_frames = 0;
		constexpr int kMaxPollFrames = 12;

		using DrawSig = std::tuple<uint64_t, uint64_t, uint32_t>;
		std::vector<ID3D11Query*> g_query_pool;
		std::vector<PendingEntry> g_pending;
		std::vector<PickedDrawInfo> g_hits;
		std::set<DrawSig> g_ignored_draws;
		int g_selected_index = -1;

		bool IsIgnoredNoLock(uint64_t vs, uint64_t ps, uint32_t ib)
		{
			return g_ignored_draws.count(DrawSig(vs, ps, ib)) > 0;
		}

		void EnsureLock()
		{
			if (!g_lock_init) {
				InitializeCriticalSection(&g_lock);
				g_lock_init = true;
			}
		}

		ID3D11Query* AcquireQuery(ID3D11Device* device, size_t index)
		{
			if (index < g_query_pool.size() && g_query_pool[index])
				return g_query_pool[index];

			D3D11_QUERY_DESC desc = {};
			desc.Query = D3D11_QUERY_OCCLUSION;
			desc.MiscFlags = 0;

			ID3D11Query* query = nullptr;
			if (FAILED(device->CreateQuery(&desc, &query)) || !query)
				return nullptr;

			if (index >= g_query_pool.size())
				g_query_pool.resize(index + 1, nullptr);
			g_query_pool[index] = query;
			return query;
		}

		bool SetClipboardTextA(const std::string& text)
		{
			if (!OpenClipboard(nullptr))
				return false;
			EmptyClipboard();
			const size_t bytes = text.size() + 1;
			HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes);
			if (!hmem) {
				CloseClipboard();
				return false;
			}
			void* dst = GlobalLock(hmem);
			if (dst) {
				std::memcpy(dst, text.c_str(), bytes);
				GlobalUnlock(hmem);
			}
			SetClipboardData(CF_TEXT, hmem);
			CloseClipboard();
			return true;
		}

		std::wstring g_help_line = L"HashPicker: MMB pick  |  Shift+[ / Shift+] cycle  |  Ctrl+Shift+C copy raw  |  Ctrl+Alt+C copy INI  |  Shift+Bksp clear";
		std::wstring g_panel_help_line = L"Shift+[ / Shift+] cycle | Ctrl+Shift+C raw | Ctrl+Alt+C INI | Shift+Bksp clear";

		void KeyPickAtCursor(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (G->hunting != HUNTING_MODE_ENABLED)
				return;
			RequestPickAtCursor();
		}

		void KeyPickNext(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (G->hunting != HUNTING_MODE_ENABLED && !HasResults())
				return;
			SelectNext();
		}

		void KeyPickPrev(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (G->hunting != HUNTING_MODE_ENABLED && !HasResults())
				return;
			SelectPrev();
		}

		void KeyPickCopyRaw(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (!HasResults())
				return;
			if (CopySelectedRaw())
				LogOverlay(LOG_INFO, "HashPicker: Copied raw hashes to clipboard\n");
		}

		void KeyPickCopyIni(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (!HasResults())
				return;
			if (CopySelectedIni())
				LogOverlay(LOG_INFO, "HashPicker: Copied INI skeleton to clipboard\n");
		}

		void KeyPickClear(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (!HasResults())
				return;
			Clear();
		}

		void KeyPickIgnore(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (!HasResults())
				return;
			IgnoreSelected();
		}

		void KeyPickClearIgnored(HackerDevice* /*device*/, void* /*private_data*/)
		{
			ClearIgnored();
		}

		void KeyPickFlipY(HackerDevice* /*device*/, void* /*private_data*/)
		{
			if (G->hunting != HUNTING_MODE_ENABLED && !HasResults())
				return;
			ToggleFlipY();
		}
	}

	bool IsCapturing()
	{
		return g_capturing.load(std::memory_order_relaxed);
	}

	bool HasResults()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		bool has = !g_hits.empty();
		LeaveCriticalSection(&g_lock);
		return has;
	}

	bool GetPickCoords(int& out_x, int& out_y, UINT& out_bb_w, UINT& out_bb_h)
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		const bool valid = (g_pick_x >= 0 && g_pick_y >= 0 && g_bb_width > 0 && g_bb_height > 0);
		if (valid) {
			out_x = g_pick_x;
			out_y = g_pick_y;
			out_bb_w = g_bb_width;
			out_bb_h = g_bb_height;
		}
		LeaveCriticalSection(&g_lock);
		return valid;
	}

	const std::vector<PickedDrawInfo>& GetHits()
	{
		return g_hits;
	}

	int GetSelectedIndex()
	{
		return g_selected_index;
	}

	const PickedDrawInfo* GetSelectedHit()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		const PickedDrawInfo* hit = nullptr;
		if (g_selected_index >= 0 && g_selected_index < (int)g_hits.size())
			hit = &g_hits[g_selected_index];
		LeaveCriticalSection(&g_lock);
		return hit;
	}

	bool ShouldHighlightDraw(uint64_t vs_hash, uint64_t ps_hash, uint32_t ib_hash)
	{
		if (!g_highlight_selected || g_selected_index < 0)
			return false;
		const PickedDrawInfo* hit = GetSelectedHit();
		if (!hit)
			return false;
		if (hit->ps_hash && hit->ps_hash != ps_hash)
			return false;
		if (hit->vs_hash && hit->vs_hash != vs_hash)
			return false;
		if (hit->ib_hash && hit->ib_hash != ib_hash)
			return false;
		return (hit->ps_hash || hit->vs_hash || hit->ib_hash);
	}

	const wchar_t* GetHelpLine()
	{
		return g_help_line.c_str();
	}

	const wchar_t* GetPanelHelpLine()
	{
		return g_panel_help_line.c_str();
	}

	void RegisterKeyBindings()
	{
		g_box_size = (std::max)(1, GetIniInt(L"Hunting", L"pick_box_size", 9, nullptr));
		g_skip_fullscreen = GetIniBool(L"Hunting", L"pick_skip_fullscreen", true, nullptr);
		g_any_rt = GetIniBool(L"Hunting", L"pick_any_rt", false, nullptr);
		g_highlight_selected = GetIniBool(L"Hunting", L"pick_highlight_selected", true, nullptr);
		g_flip_y = GetIniBool(L"Hunting", L"pick_flip_y", true, nullptr);

		auto bindOrDefault = [](const wchar_t* iniKey, const wchar_t* defaultKey, const wchar_t* defaultLabel, InputCallback cb) -> std::wstring {
			if (RegisterIniKeyBinding(L"Hunting", iniKey, cb, nullptr, 0, nullptr)) {
				std::wstring label = user_friendly_ini_key_binding(L"Hunting", iniKey);
				return label.empty() ? defaultLabel : label;
			}
			RegisterKeyBinding(iniKey, defaultKey, std::make_shared<InputCallbacks>(cb, nullptr, nullptr), 0, 0, 0);
			return defaultLabel;
		};

		const std::wstring kPick = bindOrDefault(L"pick_at_cursor", L"alt VK_LBUTTON", L"Alt+LMB", KeyPickAtCursor);
		const std::wstring kPrev = bindOrDefault(L"pick_prev", L"no_modifiers VK_PRIOR", L"PgUp", KeyPickPrev);
		const std::wstring kNext = bindOrDefault(L"pick_next", L"no_modifiers VK_NEXT", L"PgDn", KeyPickNext);
		const std::wstring kIgn  = bindOrDefault(L"pick_ignore", L"alt I", L"Alt+I", KeyPickIgnore);
		const std::wstring kUnig = bindOrDefault(L"pick_clear_ignored", L"alt shift I", L"Alt+Shift+I", KeyPickClearIgnored);
		const std::wstring kFlip = bindOrDefault(L"pick_flip_y_toggle", L"alt F", L"Alt+F", KeyPickFlipY);
		const std::wstring kCopy = bindOrDefault(L"pick_copy", L"alt C", L"Alt+C", KeyPickCopyRaw);
		const std::wstring kIni  = bindOrDefault(L"pick_copy_ini", L"alt shift C", L"Alt+Shift+C", KeyPickCopyIni);
		const std::wstring kClr  = bindOrDefault(L"pick_clear", L"alt X", L"Alt+X", KeyPickClear);

		g_help_line = L"HashPicker: " + kPick + L" pick  |  " + kPrev + L"/" + kNext + L" layers  |  " + kIgn + L" ignore  |  " + kFlip + L" flipY  |  " + kCopy + L" raw  |  " + kIni + L" INI  |  " + kClr + L" clear";
		g_panel_help_line = kPrev + L"/" + kNext + L" layer | " + kIgn + L" ignore | " + kFlip + L" flipY | " + kUnig + L" reset ign | " + kCopy + L" raw | " + kIni + L" INI | " + kClr + L" clear";
	}

	void RequestPickAtCursor()
	{
		EnsureLock();

		POINT pt = { 0, 0 };
		bool got_cursor = false;
		if (GetCursorPos(&pt) && G->hWnd) {
			if (ScreenToClient(G->hWnd, &pt))
				got_cursor = true;
		}

		EnterCriticalSection(&g_lock);
		// Clicking again near the same spot cycles deeper into the existing draw chain.
		if (g_state == State::Ready && !g_hits.empty() && got_cursor && pt.x >= 0 && pt.y >= 0 &&
			g_last_client_x >= 0 && g_last_client_y >= 0) {
			const int dx = pt.x - g_last_client_x;
			const int dy = pt.y - g_last_client_y;
			if (dx * dx + dy * dy <= kSameSpotRadiusSq) {
				g_selected_index = (g_selected_index + 1) % (int)g_hits.size();
				LeaveCriticalSection(&g_lock);
				return;
			}
		}

		if (got_cursor && pt.x >= 0 && pt.y >= 0) {
			g_pick_x = pt.x;
			g_pick_y = pt.y;
			g_last_client_x = pt.x;
			g_last_client_y = pt.y;
		} else {
			g_pick_x = -1;
			g_pick_y = -1;
			g_last_client_x = -1;
			g_last_client_y = -1;
		}
		g_pending.clear();
		g_hits.clear();
		g_selected_index = -1;
		g_draw_counter = 0;
		g_poll_frames = 0;
		g_state = State::CaptureRequested;
		LeaveCriticalSection(&g_lock);

		LogOverlay(LOG_INFO, "HashPicker: Snapshot requested...\n");
	}

	void SelectNext()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		if (!g_hits.empty()) {
			g_selected_index = (g_selected_index + 1) % (int)g_hits.size();
		}
		LeaveCriticalSection(&g_lock);
	}

	void SelectPrev()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		if (!g_hits.empty()) {
			g_selected_index = (g_selected_index - 1 + (int)g_hits.size()) % (int)g_hits.size();
		}
		LeaveCriticalSection(&g_lock);
	}

	void Clear()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		g_hits.clear();
		g_pending.clear();
		g_selected_index = -1;
		g_state = State::Idle;
		g_capturing.store(false, std::memory_order_relaxed);
		LeaveCriticalSection(&g_lock);
	}

	void IgnoreSelected()
	{
		EnsureLock();
		size_t remaining = 0;
		size_t total_ignored = 0;
		EnterCriticalSection(&g_lock);
		if (g_selected_index >= 0 && g_selected_index < (int)g_hits.size()) {
			const auto& h = g_hits[g_selected_index];
			g_ignored_draws.insert(DrawSig(h.vs_hash, h.ps_hash, h.ib_hash));
			g_hits.erase(g_hits.begin() + g_selected_index);
			if (g_hits.empty()) {
				g_selected_index = -1;
			} else if (g_selected_index >= (int)g_hits.size()) {
				g_selected_index = 0;
			}
			remaining = g_hits.size();
			total_ignored = g_ignored_draws.size();
		}
		LeaveCriticalSection(&g_lock);
		LogOverlay(LOG_INFO, "HashPicker: Ignored draw (%Iu ignored, %Iu left)\n", total_ignored, remaining);
	}

	void ClearIgnored()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		const size_t n = g_ignored_draws.size();
		g_ignored_draws.clear();
		LeaveCriticalSection(&g_lock);
		LogOverlay(LOG_INFO, "HashPicker: Cleared %Iu ignored draw(s)\n", n);
	}

	void ToggleFlipY()
	{
		EnsureLock();
		EnterCriticalSection(&g_lock);
		g_flip_y = !g_flip_y;
		const bool flipped = g_flip_y;
		if (g_pick_x >= 0 && g_pick_y >= 0) {
			g_pending.clear();
			g_hits.clear();
			g_selected_index = -1;
			g_draw_counter = 0;
			g_poll_frames = 0;
			g_state = State::CaptureRequested;
		}
		LeaveCriticalSection(&g_lock);
		LogOverlay(LOG_INFO, "HashPicker: flipY=%d (re-picking)\n", flipped ? 1 : 0);
	}

	bool CopySelectedRaw()
	{
		const PickedDrawInfo* hit = GetSelectedHit();
		if (!hit)
			return false;

		std::ostringstream oss;
		oss << std::hex << std::setfill('0');
		if (hit->vs_hash)
			oss << "vs = " << std::setw(16) << hit->vs_hash << "\n";
		if (hit->ps_hash)
			oss << "ps = " << std::setw(16) << hit->ps_hash << "\n";
		if (hit->ib_hash)
			oss << "ib = " << std::setw(8) << hit->ib_hash << "\n";
		for (int i = 0; i < 8; ++i) {
			if (hit->vb_hashes[i])
				oss << "vb" << std::dec << i << " = " << std::hex << std::setw(8) << hit->vb_hashes[i] << "\n";
		}
		for (int i = 0; i < 16; ++i) {
			if (hit->ps_tex_hashes[i])
				oss << "ps-t" << std::dec << i << " = " << std::hex << std::setw(8) << hit->ps_tex_hashes[i] << "\n";
		}
		return SetClipboardTextA(oss.str());
	}

	bool CopySelectedIni()
	{
		const PickedDrawInfo* hit = GetSelectedHit();
		if (!hit)
			return false;

		std::ostringstream oss;
		oss << std::hex << std::setfill('0');
		oss << "[ShaderOverridePick]\n";
		if (hit->ps_hash)
			oss << "hash = " << std::setw(16) << hit->ps_hash << "\n";
		else if (hit->vs_hash)
			oss << "hash = " << std::setw(16) << hit->vs_hash << "\n";

		if (hit->ib_hash)
			oss << "checktextureoverride = ib\n";
		for (int i = 0; i < 8; ++i) {
			if (hit->vb_hashes[i]) {
				oss << "checktextureoverride = vb" << std::dec << i << "\n";
				break;
			}
		}
		for (int i = 0; i < 16; ++i) {
			if (hit->ps_tex_hashes[i])
				oss << "checktextureoverride = ps-t" << std::dec << i << "\n";
		}
		if (hit->ib_hash) {
			oss << "\n[TextureOverridePickIB]\n";
			oss << "hash = " << std::setw(8) << hit->ib_hash << "\n";
			oss << "; handling = skip\n";
		}
		return SetClipboardTextA(oss.str());
	}

	void OnPresent(ID3D11Device* /*device*/, ID3D11DeviceContext* context, UINT backbuffer_w, UINT backbuffer_h)
	{
		if (!context)
			return;

		EnsureLock();
		EnterCriticalSection(&g_lock);

		g_bb_width = backbuffer_w;
		g_bb_height = backbuffer_h;

		if (g_state == State::CaptureRequested) {
			if (g_pick_x < 0 || g_pick_y < 0) {
				g_pick_x = (int)(backbuffer_w / 2);
				g_pick_y = (int)(backbuffer_h / 2);
			}
			// Scale window client coords to backbuffer coords if window size differs
			RECT client = {};
			if (G->hWnd && GetClientRect(G->hWnd, &client)) {
				int cw = client.right - client.left;
				int ch = client.bottom - client.top;
				if (cw > 0 && ch > 0 && (cw != (int)backbuffer_w || ch != (int)backbuffer_h)) {
					g_pick_x = (int)((double)g_pick_x * backbuffer_w / cw);
					g_pick_y = (int)((double)g_pick_y * backbuffer_h / ch);
				}
			}
			g_pick_x = (std::max)(0, (std::min)(g_pick_x, (int)backbuffer_w - 1));
			g_pick_y = (std::max)(0, (std::min)(g_pick_y, (int)backbuffer_h - 1));

			g_state = State::Capturing;
			g_capturing.store(true, std::memory_order_relaxed);
		}
		else if (g_state == State::Capturing) {
			// Finished capturing one full frame — transition to async polling.
			g_capturing.store(false, std::memory_order_relaxed);
			g_state = g_pending.empty() ? State::Ready : State::Polling;
			g_poll_frames = 0;
			if (g_state == State::Ready) {
				LeaveCriticalSection(&g_lock);
				LogOverlay(LOG_INFO, "HashPicker: No main-RT draws captured\n");
				return;
			}
		}
		else if (g_state == State::Polling) {
			g_poll_frames++;
			bool all_done = true;
			for (auto& entry : g_pending) {
				if (entry.resolved || !entry.query)
					continue;
				UINT64 samples = 0;
				HRESULT hr = context->GetData(entry.query, &samples, sizeof(samples), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (hr == S_OK) {
					entry.info.samples_passed = samples;
					entry.resolved = true;
				} else {
					all_done = false;
				}
			}

			if (all_done || g_poll_frames >= kMaxPollFrames) {
				g_hits.clear();
				for (const auto& entry : g_pending) {
					if (!entry.resolved || entry.info.samples_passed == 0)
						continue;
					if (IsIgnoredNoLock(entry.info.vs_hash, entry.info.ps_hash, entry.info.ib_hash))
						continue;
					if (g_skip_fullscreen && entry.info.is_fullscreen_quad)
						continue;
					g_hits.push_back(entry.info);
				}

				// If skipping fullscreen passes removed everything, keep non-ignored draws so the user still sees what hit.
				if (g_hits.empty() && g_skip_fullscreen) {
					for (const auto& entry : g_pending) {
						if (!entry.resolved || entry.info.samples_passed == 0)
							continue;
						if (IsIgnoredNoLock(entry.info.vs_hash, entry.info.ps_hash, entry.info.ib_hash))
							continue;
						g_hits.push_back(entry.info);
					}
				}

				// Sort topmost draw order first.
				std::sort(g_hits.begin(), g_hits.end(), [](const PickedDrawInfo& a, const PickedDrawInfo& b) {
					return a.draw_order > b.draw_order;
				});

				g_pending.clear();
				g_selected_index = g_hits.empty() ? -1 : 0;
				g_state = State::Ready;

				const size_t count = g_hits.size();
				LeaveCriticalSection(&g_lock);
				LogOverlay(LOG_INFO, "HashPicker: %Iu draw(s) hit at (%d, %d)\n", count, g_pick_x, g_pick_y);
				return;
			}
		}

		LeaveCriticalSection(&g_lock);
	}

	void BeginDraw(
		ID3D11Device* device,
		ID3D11DeviceContext* context,
		DrawContext& data,
		uint64_t vs_hash,
		uint64_t ps_hash,
		uint32_t ib_hash,
		const uint32_t* vb_hashes,
		UINT vb_count,
		PickDrawScope& out_scope)
	{
		out_scope = {};
		if (!g_capturing.load(std::memory_order_relaxed))
			return;
		if (!device || !context || data.call_info.skip || data.call_info.hunting_skip)
			return;
		if (context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return;

		// Check bound render target (skip depth-only passes & off-resolution targets by default).
		ID3D11RenderTargetView* rtv = nullptr;
		context->OMGetRenderTargets(1, &rtv, nullptr);
		if (!rtv)
			return;

		ID3D11Resource* rt_res = nullptr;
		rtv->GetResource(&rt_res);
		rtv->Release();
		if (!rt_res)
			return;

		UINT rt_w = 0, rt_h = 0;
		ID3D11Texture2D* tex2d = nullptr;
		if (SUCCEEDED(rt_res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex2d)) && tex2d) {
			D3D11_TEXTURE2D_DESC tdesc = {};
			tex2d->GetDesc(&tdesc);
			rt_w = tdesc.Width;
			rt_h = tdesc.Height;
			tex2d->Release();
		}
		rt_res->Release();

		if (!rt_w || !rt_h)
			return;
		if (!g_any_rt && g_bb_width > 0 && g_bb_height > 0) {
			if (rt_w != g_bb_width || rt_h != g_bb_height)
				return;
		}

		// Save current rasterizer state & scissor rects.
		context->RSGetState(&out_scope.orig_rs);
		out_scope.orig_scissor_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		context->RSGetScissorRects(&out_scope.orig_scissor_count, out_scope.orig_scissors);

		D3D11_RASTERIZER_DESC rdesc = {};
		if (out_scope.orig_rs) {
			out_scope.orig_rs->GetDesc(&rdesc);
		} else {
			rdesc.FillMode = D3D11_FILL_SOLID;
			rdesc.CullMode = D3D11_CULL_BACK;
			rdesc.DepthClipEnable = TRUE;
		}

		if (!rdesc.ScissorEnable) {
			rdesc.ScissorEnable = TRUE;
			ID3D11RasterizerState* scissor_rs = nullptr;
			if (SUCCEEDED(device->CreateRasterizerState(&rdesc, &scissor_rs)) && scissor_rs) {
				context->RSSetState(scissor_rs);
				scissor_rs->Release();
				out_scope.created_rs = true;
			}
		}

		const int half = g_box_size / 2;
		const LONG sx = (g_bb_width > 0) ? (LONG)((double)g_pick_x * rt_w / g_bb_width) : (LONG)g_pick_x;
		LONG sy = (g_bb_height > 0) ? (LONG)((double)g_pick_y * rt_h / g_bb_height) : (LONG)g_pick_y;
		if (g_flip_y)
			sy = (LONG)rt_h - 1 - sy;

		D3D11_RECT pick_rect = {};
		pick_rect.left = (std::max)(0L, sx - half);
		pick_rect.top = (std::max)(0L, sy - half);
		pick_rect.right = (std::min)((LONG)rt_w, sx + half + 1);
		pick_rect.bottom = (std::min)((LONG)rt_h, sy + half + 1);
		context->RSSetScissorRects(1, &pick_rect);

		// Snapshot bound ps-t0..ps-t15 hashes.
		PickedDrawInfo info = {};
		info.vs_hash = vs_hash;
		info.ps_hash = ps_hash;
		info.ib_hash = ib_hash;
		info.rt_width = rt_w;
		info.rt_height = rt_h;
		info.vertex_count = data.call_info.VertexCount;
		info.index_count = data.call_info.IndexCount;
		info.instance_count = data.call_info.InstanceCount;
		// Only treat 3-vertex triangles as fullscreen post-process passes so 4/6-vertex billboard/sprite/UI quads are kept.
		info.is_fullscreen_quad =
			(info.instance_count <= 1) &&
			((info.index_count == 3 && info.vertex_count == 0) ||
			 (info.index_count == 0 && info.vertex_count == 3));

		const UINT vb_limit = (std::min)(vb_count, (UINT)8);
		for (UINT i = 0; i < vb_limit; ++i)
			info.vb_hashes[i] = vb_hashes[i];

		ID3D11ShaderResourceView* srvs[16] = {};
		context->PSGetShaderResources(0, 16, srvs);
		for (int i = 0; i < 16; ++i) {
			if (!srvs[i])
				continue;
			ID3D11Resource* res = nullptr;
			srvs[i]->GetResource(&res);
			if (res) {
				info.ps_tex_hashes[i] = GetResourceHash(res);
				res->Release();
			}
			srvs[i]->Release();
		}

		EnterCriticalSection(&g_lock);
		info.draw_order = ++g_draw_counter;
		ID3D11Query* query = AcquireQuery(device, g_pending.size());
		if (query) {
			PendingEntry entry;
			entry.info = info;
			entry.query = query;
			g_pending.push_back(entry);
			out_scope.query = query;
			out_scope.active = true;
		}
		LeaveCriticalSection(&g_lock);

		if (out_scope.active && out_scope.query) {
			context->Begin(out_scope.query);
		} else {
			// Restore state if query allocation failed.
			context->RSSetScissorRects(out_scope.orig_scissor_count, out_scope.orig_scissors);
			if (out_scope.created_rs)
				context->RSSetState(out_scope.orig_rs);
			if (out_scope.orig_rs) {
				out_scope.orig_rs->Release();
				out_scope.orig_rs = nullptr;
			}
		}
	}

	void EndDraw(ID3D11DeviceContext* context, PickDrawScope& scope)
	{
		if (!scope.active)
			return;

		if (scope.query && context)
			context->End(scope.query);

		if (context) {
			context->RSSetScissorRects(scope.orig_scissor_count, scope.orig_scissors);
			if (scope.created_rs)
				context->RSSetState(scope.orig_rs);
		}

		if (scope.orig_rs) {
			scope.orig_rs->Release();
			scope.orig_rs = nullptr;
		}
		scope.active = false;
	}

	namespace
	{
		ID3D11Texture2D* g_mask_tex = nullptr;
		ID3D11RenderTargetView* g_mask_rtv = nullptr;
		ID3D11ShaderResourceView* g_mask_srv = nullptr;
		ID3D11PixelShader* g_mask_ps = nullptr;
		ID3D11VertexShader* g_outline_vs = nullptr;
		ID3D11PixelShader* g_outline_ps = nullptr;
		ID3D11BlendState* g_mask_blend = nullptr;
		ID3D11BlendState* g_outline_blend = nullptr;
		ID3D11DepthStencilState* g_outline_ds = nullptr;
		ID3D11RasterizerState* g_outline_rs = nullptr;
		ID3D11Buffer* g_outline_cb = nullptr;
		UINT g_mask_w = 0;
		UINT g_mask_h = 0;
		bool g_outline_shaders_failed = false;
		bool g_mask_has_draws = false;

		void ReleaseOutlineMask()
		{
			if (g_mask_srv) { g_mask_srv->Release(); g_mask_srv = nullptr; }
			if (g_mask_rtv) { g_mask_rtv->Release(); g_mask_rtv = nullptr; }
			if (g_mask_tex) { g_mask_tex->Release(); g_mask_tex = nullptr; }
			g_mask_w = 0;
			g_mask_h = 0;
			g_mask_has_draws = false;
		}

		bool EnsureOutlineResources(ID3D11Device* device, UINT width, UINT height)
		{
			if (!device || width == 0 || height == 0 || g_outline_shaders_failed)
				return false;

			if (!g_mask_ps || !g_outline_vs || !g_outline_ps) {
				const char* mask_ps_hlsl =
					"float4 main() : SV_Target0 { return float4(1.0, 0.0, 0.0, 1.0); }\n";
				const char* outline_vs_hlsl =
					"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
					"VSOut main(uint id : SV_VertexID) {\n"
					"    VSOut o;\n"
					"    float2 uv = float2((id << 1) & 2, id & 2);\n"
					"    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
					"    o.uv = uv;\n"
					"    return o;\n"
					"}\n";
				// Adapted from OverworldMarkers_Outline_PS.hlsl: 5x5 anti-aliased edge detect + subtle interior tint.
				const char* outline_ps_hlsl =
					"cbuffer FlipCB : register(b0) { float g_flip_y; float3 _pad; };\n"
					"Texture2D<float> MaskTex : register(t0);\n"
					"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
					"float4 main(VSOut input) : SV_Target0 {\n"
					"    uint mw = 0u, mh = 0u;\n"
					"    MaskTex.GetDimensions(mw, mh);\n"
					"    if (mw == 0u || mh == 0u) discard;\n"
					"    float sy = (g_flip_y > 0.5) ? (1.0 - input.uv.y) : input.uv.y;\n"
					"    int2 p = int2(clamp(int(input.uv.x * float(mw)), 0, int(mw) - 1),\n"
					"                  clamp(int(sy * float(mh)), 0, int(mh) - 1));\n"
					"    float center = MaskTex.Load(int3(p, 0));\n"
					"    float ring = 0.0;\n"
					"    float hits = 0.0;\n"
					"    [unroll]\n"
					"    for (int dy = -2; dy <= 2; ++dy) {\n"
					"        [unroll]\n"
					"        for (int dx = -2; dx <= 2; ++dx) {\n"
					"            if (dx == 0 && dy == 0) continue;\n"
					"            int nx = clamp(p.x + dx, 0, int(mw) - 1);\n"
					"            int ny = clamp(p.y + dy, 0, int(mh) - 1);\n"
					"            float v = MaskTex.Load(int3(nx, ny, 0));\n"
					"            if (v > 0.5) {\n"
					"                float d = length(float2(float(dx), float(dy)));\n"
					"                ring = max(ring, saturate(1.0 - max(d - 0.85, 0.0) / 1.45));\n"
					"                if (abs(dx) <= 1 && abs(dy) <= 1) hits += 1.0;\n"
					"            }\n"
					"        }\n"
					"    }\n"
					"    float inner_fill = max(step(0.5, center), smoothstep(6.0, 8.0, hits));\n"
					"    float edge_alpha = (1.0 - inner_fill) * smoothstep(0.08, 0.72, ring) * 0.95;\n"
					"    float fill_alpha = inner_fill * 0.09;\n"
					"    float alpha = max(edge_alpha, fill_alpha);\n"
					"    if (alpha <= 0.01) discard;\n"
					"    return float4(0.0, 0.95, 1.0, alpha);\n"
					"}\n";

				ID3DBlob* blob = nullptr;
				HRESULT hr = D3DCompile(mask_ps_hlsl, std::strlen(mask_ps_hlsl), "HP_MaskPS", nullptr, nullptr, "main", "ps_4_0", 0, 0, &blob, nullptr);
				if (FAILED(hr) || !blob || FAILED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_mask_ps))) {
					if (blob) blob->Release();
					g_outline_shaders_failed = true;
					return false;
				}
				blob->Release();

				blob = nullptr;
				hr = D3DCompile(outline_vs_hlsl, std::strlen(outline_vs_hlsl), "HP_OutlineVS", nullptr, nullptr, "main", "vs_4_0", 0, 0, &blob, nullptr);
				if (FAILED(hr) || !blob || FAILED(device->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_outline_vs))) {
					if (blob) blob->Release();
					g_outline_shaders_failed = true;
					return false;
				}
				blob->Release();

				blob = nullptr;
				hr = D3DCompile(outline_ps_hlsl, std::strlen(outline_ps_hlsl), "HP_OutlinePS", nullptr, nullptr, "main", "ps_4_0", 0, 0, &blob, nullptr);
				if (FAILED(hr) || !blob || FAILED(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &g_outline_ps))) {
					if (blob) blob->Release();
					g_outline_shaders_failed = true;
					return false;
				}
				blob->Release();

				D3D11_BLEND_DESC mbd = {};
				mbd.RenderTarget[0].BlendEnable = FALSE;
				mbd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
				device->CreateBlendState(&mbd, &g_mask_blend);

				D3D11_BLEND_DESC obd = {};
				obd.RenderTarget[0].BlendEnable = TRUE;
				obd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
				obd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
				obd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
				obd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
				obd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
				obd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
				obd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
				device->CreateBlendState(&obd, &g_outline_blend);

				D3D11_DEPTH_STENCIL_DESC dsd = {};
				dsd.DepthEnable = FALSE;
				dsd.StencilEnable = FALSE;
				device->CreateDepthStencilState(&dsd, &g_outline_ds);

				D3D11_RASTERIZER_DESC rsd = {};
				rsd.FillMode = D3D11_FILL_SOLID;
				rsd.CullMode = D3D11_CULL_NONE;
				rsd.DepthClipEnable = FALSE;
				rsd.ScissorEnable = FALSE;
				device->CreateRasterizerState(&rsd, &g_outline_rs);

				D3D11_BUFFER_DESC cbd = {};
				cbd.ByteWidth = 16;
				cbd.Usage = D3D11_USAGE_DEFAULT;
				cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				device->CreateBuffer(&cbd, nullptr, &g_outline_cb);
			}

			if (!g_mask_tex || g_mask_w != width || g_mask_h != height) {
				ReleaseOutlineMask();
				D3D11_TEXTURE2D_DESC td = {};
				td.Width = width;
				td.Height = height;
				td.MipLevels = 1;
				td.ArraySize = 1;
				td.Format = DXGI_FORMAT_R8_UNORM;
				td.SampleDesc.Count = 1;
				td.Usage = D3D11_USAGE_DEFAULT;
				td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
				if (FAILED(device->CreateTexture2D(&td, nullptr, &g_mask_tex)) || !g_mask_tex)
					return false;
				if (FAILED(device->CreateRenderTargetView(g_mask_tex, nullptr, &g_mask_rtv)) || !g_mask_rtv) {
					ReleaseOutlineMask();
					return false;
				}
				if (FAILED(device->CreateShaderResourceView(g_mask_tex, nullptr, &g_mask_srv)) || !g_mask_srv) {
					ReleaseOutlineMask();
					return false;
				}
				g_mask_w = width;
				g_mask_h = height;
			}
			return (g_mask_rtv && g_mask_srv && g_mask_ps && g_outline_vs && g_outline_ps);
		}
	}

	void DrawMaskForHighlight(ID3D11Device* device, ID3D11DeviceContext* context, const DrawContext& data)
	{
		if (!device || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return;
		if (g_bb_width == 0 || g_bb_height == 0)
			return;
		if (!EnsureOutlineResources(device, g_bb_width, g_bb_height))
			return;

		ID3D11RenderTargetView* orig_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
		ID3D11DepthStencilView* orig_dsv = nullptr;
		context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, orig_rtvs, &orig_dsv);

		ID3D11BlendState* orig_blend = nullptr;
		FLOAT orig_bf[4] = {};
		UINT orig_sm = 0;
		context->OMGetBlendState(&orig_blend, orig_bf, &orig_sm);

		ID3D11PixelShader* orig_ps = nullptr;
		ID3D11ClassInstance* orig_ci[16] = {};
		UINT orig_ci_count = 16;
		context->PSGetShader(&orig_ps, orig_ci, &orig_ci_count);

		ID3D11DepthStencilView* use_dsv = nullptr;
		if (orig_dsv) {
			ID3D11Resource* dres = nullptr;
			orig_dsv->GetResource(&dres);
			if (dres) {
				ID3D11Texture2D* dtex = nullptr;
				if (SUCCEEDED(dres->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&dtex)) && dtex) {
					D3D11_TEXTURE2D_DESC ddesc = {};
					dtex->GetDesc(&ddesc);
					if (ddesc.Width == g_mask_w && ddesc.Height == g_mask_h && ddesc.SampleDesc.Count == 1)
						use_dsv = orig_dsv;
					dtex->Release();
				}
				dres->Release();
			}
		}

		context->OMSetRenderTargets(1, &g_mask_rtv, use_dsv);
		context->OMSetBlendState(g_mask_blend, nullptr, 0xFFFFFFFF);
		context->PSSetShader(g_mask_ps, nullptr, 0);

		const DrawCallInfo& ci = data.call_info;
		switch (ci.type) {
		case DrawCall::DrawIndexed:
			context->DrawIndexed(ci.IndexCount, ci.FirstIndex, (INT)ci.FirstVertex);
			g_mask_has_draws = true;
			break;
		case DrawCall::Draw:
			context->Draw(ci.VertexCount, ci.FirstVertex);
			g_mask_has_draws = true;
			break;
		case DrawCall::DrawIndexedInstanced:
			context->DrawIndexedInstanced(ci.IndexCount, ci.InstanceCount, ci.FirstIndex, (INT)ci.FirstVertex, ci.FirstInstance);
			g_mask_has_draws = true;
			break;
		case DrawCall::DrawInstanced:
			context->DrawInstanced(ci.VertexCount, ci.InstanceCount, ci.FirstVertex, ci.FirstInstance);
			g_mask_has_draws = true;
			break;
		default:
			break;
		}

		context->PSSetShader(orig_ps, orig_ci, orig_ci_count);
		context->OMSetBlendState(orig_blend, orig_bf, orig_sm);
		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, orig_rtvs, orig_dsv);

		for (UINT i = 0; i < orig_ci_count; ++i) {
			if (orig_ci[i]) orig_ci[i]->Release();
		}
		if (orig_ps) orig_ps->Release();
		if (orig_blend) orig_blend->Release();
		if (orig_dsv) orig_dsv->Release();
		for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (orig_rtvs[i]) orig_rtvs[i]->Release();
		}
	}

	void CompositeOutline(ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* swap_chain)
	{
		if (!g_mask_has_draws || !g_mask_rtv || !g_mask_srv || !device || !context || !swap_chain)
			return;
		if (G->hunting != HUNTING_MODE_ENABLED) {
			const float clear_col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			context->ClearRenderTargetView(g_mask_rtv, clear_col);
			g_mask_has_draws = false;
			return;
		}

		ID3D11Texture2D* backbuffer = nullptr;
		if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backbuffer)) || !backbuffer)
			return;

		ID3D11RenderTargetView* bb_rtv = nullptr;
		if (FAILED(device->CreateRenderTargetView(backbuffer, nullptr, &bb_rtv)) || !bb_rtv) {
			backbuffer->Release();
			return;
		}
		backbuffer->Release();

		ID3D11RenderTargetView* orig_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
		ID3D11DepthStencilView* orig_dsv = nullptr;
		context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, orig_rtvs, &orig_dsv);

		D3D11_VIEWPORT orig_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
		UINT orig_vp_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		context->RSGetViewports(&orig_vp_count, orig_vps);

		D3D11_PRIMITIVE_TOPOLOGY orig_topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		context->IAGetPrimitiveTopology(&orig_topo);
		ID3D11InputLayout* orig_il = nullptr;
		context->IAGetInputLayout(&orig_il);

		ID3D11VertexShader* orig_vs = nullptr;
		ID3D11ClassInstance* orig_vci[16] = {};
		UINT orig_vci_count = 16;
		context->VSGetShader(&orig_vs, orig_vci, &orig_vci_count);

		ID3D11PixelShader* orig_ps = nullptr;
		ID3D11ClassInstance* orig_pci[16] = {};
		UINT orig_pci_count = 16;
		context->PSGetShader(&orig_ps, orig_pci, &orig_pci_count);

		ID3D11ShaderResourceView* orig_srv0 = nullptr;
		context->PSGetShaderResources(0, 1, &orig_srv0);

		ID3D11Buffer* orig_cb0 = nullptr;
		context->PSGetConstantBuffers(0, 1, &orig_cb0);

		ID3D11BlendState* orig_blend = nullptr;
		FLOAT orig_bf[4] = {};
		UINT orig_sm = 0;
		context->OMGetBlendState(&orig_blend, orig_bf, &orig_sm);

		ID3D11DepthStencilState* orig_ds = nullptr;
		UINT orig_sr = 0;
		context->OMGetDepthStencilState(&orig_ds, &orig_sr);

		ID3D11RasterizerState* orig_rs = nullptr;
		context->RSGetState(&orig_rs);

		if (g_outline_cb) {
			const float flip_data[4] = { g_flip_y ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
			context->UpdateSubresource(g_outline_cb, 0, nullptr, flip_data, 0, 0);
		}

		D3D11_VIEWPORT vp = {};
		vp.Width = (FLOAT)g_mask_w;
		vp.Height = (FLOAT)g_mask_h;
		vp.MaxDepth = 1.0f;

		context->OMSetRenderTargets(1, &bb_rtv, nullptr);
		context->RSSetViewports(1, &vp);
		context->RSSetState(g_outline_rs);
		context->OMSetDepthStencilState(g_outline_ds, 0);
		context->OMSetBlendState(g_outline_blend, nullptr, 0xFFFFFFFF);
		context->IASetInputLayout(nullptr);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		context->VSSetShader(g_outline_vs, nullptr, 0);
		context->PSSetShader(g_outline_ps, nullptr, 0);
		context->PSSetConstantBuffers(0, 1, &g_outline_cb);
		context->PSSetShaderResources(0, 1, &g_mask_srv);
		context->Draw(3, 0);

		ID3D11ShaderResourceView* null_srv = nullptr;
		context->PSSetShaderResources(0, 1, &null_srv);

		context->RSSetState(orig_rs);
		context->OMSetDepthStencilState(orig_ds, orig_sr);
		context->OMSetBlendState(orig_blend, orig_bf, orig_sm);
		context->PSSetConstantBuffers(0, 1, &orig_cb0);
		context->PSSetShaderResources(0, 1, &orig_srv0);
		context->PSSetShader(orig_ps, orig_pci, orig_pci_count);
		context->VSSetShader(orig_vs, orig_vci, orig_vci_count);
		context->IASetInputLayout(orig_il);
		context->IASetPrimitiveTopology(orig_topo);
		context->RSSetViewports(orig_vp_count, orig_vps);
		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, orig_rtvs, orig_dsv);

		const float clear_col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		context->ClearRenderTargetView(g_mask_rtv, clear_col);
		g_mask_has_draws = false;

		if (orig_rs) orig_rs->Release();
		if (orig_ds) orig_ds->Release();
		if (orig_blend) orig_blend->Release();
		if (orig_cb0) orig_cb0->Release();
		if (orig_srv0) orig_srv0->Release();
		for (UINT i = 0; i < orig_pci_count; ++i) { if (orig_pci[i]) orig_pci[i]->Release(); }
		if (orig_ps) orig_ps->Release();
		for (UINT i = 0; i < orig_vci_count; ++i) { if (orig_vci[i]) orig_vci[i]->Release(); }
		if (orig_vs) orig_vs->Release();
		if (orig_il) orig_il->Release();
		if (orig_dsv) orig_dsv->Release();
		for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
			if (orig_rtvs[i]) orig_rtvs[i]->Release();
		}
		bb_rtv->Release();
	}
}
