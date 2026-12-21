#pragma once
// Declarations shared by the overlay translation units (overlay.cpp, terrainbatch.cpp, settings.cpp). Not a public header: the rest of the
// plugin only sees overlay.h.
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"

namespace rs::ov
{
	using Microsoft::WRL::ComPtr;

	// ---- view state, defined in overlay.cpp, read and written by the settings code
	extern bool  g_panelOn;                // the Outpost Resources panel (off by default)
	extern bool  g_miniVisible;
	extern float g_zoomMini;               // half-width of the mini map in metres (zoom keys)
	extern std::atomic<bool> g_smEnabled;  // draw resources over the in-game Surface Map (also switched by the game-menu button on the UI thread)
	extern bool  g_mapCoordinates, g_coordinateDMS;
	extern float g_miniInner, g_miniOuter, g_overlayInner, g_overlayOuter;
	extern unsigned g_ringRGB, g_otherRingRGB;   // ring colors as 0xRRGGBB: the ring at the outpost radius, and rings at any other radius

	// Text size of every panel we draw (settings.ini fontSize, in pixels). Backgrounds, spacing and margins follow it through UiScale().
	constexpr float kDefaultFontSize = 13.f;   // ImGui's built-in font: the size the layout was designed for
	extern float g_fontSize;
	inline float UiScale() { return g_fontSize / kDefaultFontSize; }

	// ---- settings.cpp
	void LoadSettings();             // read settings.ini (writes the defaults when it is missing) and apply it
	void SaveSettingsIfChanged();    // write settings.ini when a view changed; retries at most every five seconds after a failure

	// one settings.ini line by name, for the OSF Settings menu
	std::string SettingText(const char* name, bool builtIn);          // the current (or built-in) value as the file writes it
	bool ValidSetting(const char* name, const std::string& value);    // any thread
	void ApplySetting(const char* name, const std::string& value);    // render thread

	// ---- terrainbatch.cpp
	struct SmQuad { ImVec2 p[4]; ImU32 col; };
	static_assert(sizeof(SmQuad) == 36); // StructuredBuffer stride, including packed ImGui RGBA

	// Present publishes an immutable upload. A recorded list may not have reached
	// ExecuteCommandLists yet, so a Present fence alone cannot retire that upload.
	struct TerrainBatch {
		ComPtr<ID3D12Resource> upload;
		ComPtr<ID3D12Fence> fence;
		ComPtr<ID3D12CommandQueue> queue;
		UINT64 value = 0;
		UINT count = 0, width = 0, height = 0;
		bool preUI = false;
		int generation = -1;
		bool busy = false;
		ID3D12CommandList* recording = nullptr; // identity only, never dereferenced
		void* mapped = nullptr;                 // upload heaps stay mapped for the life of the buffer
		unsigned unmatchedPresents = 0;         // Presents since the reservation without a matching ExecuteCommandLists
	};
	constexpr size_t kTerrainPoolSize = 6;
	using TerrainSubmissions = std::array<TerrainBatch*, kTerrainPoolSize>;

	using CompositeFn = void (*)(void*, void*, void*);
	using FindPassResourceFn = const unsigned char* (*)(void*, const void*);
	extern CompositeFn originalComposite;
	extern FindPassResourceFn findPassResource;

	extern ComPtr<ID3D12RootSignature> terrainRoot;
	extern ComPtr<ID3D12PipelineState> terrainPipeline;
	extern std::atomic<bool> terrainFailed;
	// A reservation is valid for one Present interval. Lifecycle changes retire old acknowledgements.
	extern std::atomic<UINT64> terrainFrame, terrainDrawn;
	extern UINT outputWidth, outputHeight;
	extern bool compatibleOutput;
	extern std::array<TerrainBatch, kTerrainPoolSize> terrainPool;
	extern std::mutex terrainMutex;
	extern std::atomic<bool> terrainPublished;
	extern bool terrainWanted;       // Present thread only
	extern bool drawPresentBatch;
	extern std::atomic<unsigned> terrainPending;
	extern std::vector<SmQuad> lastPublishedQuads;

	void CheckOutput(const D3D12_RESOURCE_DESC& bb);
	void InvalidateTerrain();
	// Present thread. Frees the upload buffers, fences and pipeline once the GPU is done with every slot; false while any is still in use.
	bool ReleaseTerrainGpu();
	bool PublishTerrain(ID3D12Device* device, const std::vector<SmQuad>& quads, int generation, bool preUI);
	bool TerrainUnchanged(const std::vector<SmQuad>& quads, int generation, bool preUI);
	void RememberPublished(const std::vector<SmQuad>& quads, int generation, bool preUI);
	void AgeTerrainReservations();
	TerrainBatch* ReserveTerrain(ID3D12CommandList* list, bool preUI, UINT w = 0, UINT h = 0, UINT64 frame = 0);
	void MatchTerrainLists(TerrainSubmissions& submitted, UINT count, ID3D12CommandList* const* lists);
	void TerrainSubmitted(ID3D12CommandQueue* queue, const TerrainSubmissions& submitted);
	void RecordTerrain(ID3D12GraphicsCommandList* list, const TerrainBatch& batch, UINT w, UINT h);
	void HookComposite(void* renderer, void* graph, void* pass);   // MinHook detour of the Surface Map composite pass
}
