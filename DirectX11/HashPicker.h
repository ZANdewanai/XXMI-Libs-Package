#pragma once

#include <cstdint>
#include <vector>
#include <d3d11_1.h>

struct DrawContext;

struct PickedDrawInfo
{
	uint64_t draw_order = 0;
	uint64_t samples_passed = 0;

	uint64_t vs_hash = 0;
	uint64_t ps_hash = 0;
	uint32_t ib_hash = 0;
	uint32_t vb_hashes[8] = {};
	uint32_t ps_tex_hashes[16] = {};

	uint32_t rt_width = 0;
	uint32_t rt_height = 0;
	uint32_t vertex_count = 0;
	uint32_t index_count = 0;
	uint32_t instance_count = 0;
	bool is_fullscreen_quad = false;
};

struct PickDrawScope
{
	bool active = false;
	ID3D11Query* query = nullptr;
	ID3D11RasterizerState* orig_rs = nullptr;
	D3D11_RECT orig_scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT orig_scissor_count = 0;
	bool created_rs = false;
};

namespace HashPicker
{
	// Config (parsed from [Hunting] in d3dx.ini)
	extern int g_box_size;
	extern bool g_skip_fullscreen;
	extern bool g_any_rt;
	extern bool g_highlight_selected;
	extern bool g_flip_y;

	// State queries
	bool IsCapturing();
	bool HasResults();
	bool GetPickCoords(int& out_x, int& out_y, UINT& out_bb_w, UINT& out_bb_h);
	const std::vector<PickedDrawInfo>& GetHits();
	int GetSelectedIndex();
	const PickedDrawInfo* GetSelectedHit();
	const wchar_t* GetHelpLine();
	const wchar_t* GetPanelHelpLine();

	// Should the current draw be highlighted (pink) to visually confirm the selected pick?
	bool ShouldHighlightDraw(uint64_t vs_hash, uint64_t ps_hash, uint32_t ib_hash);

	// Lifecycle hooks
	void RegisterKeyBindings();
	void RequestPickAtCursor();
	void SelectNext();
	void SelectPrev();
	void Clear();
	void IgnoreSelected();
	void ClearIgnored();
	void ToggleFlipY();
	bool CopySelectedRaw();
	bool CopySelectedIni();

	// Per-frame & per-draw hooks
	void OnPresent(ID3D11Device* device, ID3D11DeviceContext* context, UINT backbuffer_w, UINT backbuffer_h);
	void CompositeOutline(ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* swap_chain);
	void DrawMaskForHighlight(ID3D11Device* device, ID3D11DeviceContext* context, const DrawContext& data);
	void BeginDraw(
		ID3D11Device* device,
		ID3D11DeviceContext* context,
		DrawContext& data,
		uint64_t vs_hash,
		uint64_t ps_hash,
		uint32_t ib_hash,
		const uint32_t* vb_hashes,
		UINT vb_count,
		PickDrawScope& out_scope);
	void EndDraw(ID3D11DeviceContext* context, PickDrawScope& scope);
}
