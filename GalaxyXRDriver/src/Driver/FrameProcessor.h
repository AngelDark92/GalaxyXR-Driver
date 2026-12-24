#pragma once
#include "openvr_driver.h"
#include "../Config/Config.h"
#include "../Config/SdrColorPolicy.h"
#include "LayerRouting.h"
#include <cstdint>
#include <array>

// Phase 2: GPU processing of direct mode layer textures before the headset
// driver (vrlink) consumes them.
//
// Contract (observed from the vrlink direct mode path):
// - Layer textures are per eye, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, legacy shared
//   handles (unTextureFlags == 0), full 0-1 bounds, no depth.
// - SteamVR 2.19.1+ also submits a foveal inset as layer 2 (own textures; its
//   bounds are read as the placement in the full view, an assumption the
//   logs still have to confirm, see LayerRouting.h). It is processed with the
//   full view, same settings, drawn in full-view coordinates.
// - Synchronization between the app device and the driver device is done via a
//   keyed mutex on the sync texture passed to Present. Acquiring it guarantees
//   the app's rendering into the layer textures has completed; our release
//   followed by vrlink's own acquire orders vrlink's reads after our writes.
//
// Everything is fail safe: any error results in the frame being forwarded
// unprocessed and a (rate limited) log line.

// settings snapshot copied from driverConfig once per frame
struct FrameProcessSettings{
	StreamFrameConfig config = {};
	uint64_t debugGeneration = 0;
	// 2026-09-19 SDR10 baseline: effective color/post-pack/VUI policy for
	// this frame, resolved ONCE under driverConfigLock from the same
	// snapshot as config (gxr::ResolveSdr10Policy). both eyes and the
	// encode config read this, so a mid-frame toggle cannot mix pre-toggle
	// NVENC policy with post-toggle color constants. inactive = passthrough
	// of config, so the off path is unchanged.
	gxr::Sdr10BaselinePolicy policy = {};
	// false while dashboard is open (compositor shader already applies the color
	// adjustments to the flattened scene in that state). does not gate cas/dither.
	bool applyColor = true;
	// stationary dimming factor, 0 bright to 1 black, applied after everything
	double dimAmount = 0;
	// the pass moves pixels this frame (distortion curve, alignment shift or
	// displacement map). Decides whether the foveal inset needs the
	// unprocessed full view to sample where the warp leaves its texture.
	bool remapActive = false;
	// live gaze from the eye tracking tap, sampled on the Present thread.
	// unit direction in HMD space (origin is the head origin; vrlink
	// publishes a combined ray with zero origin), valid=false when the tap
	// has no fresh sample.
	bool gazeValid = false;
	double gazeDirX = 0;
	double gazeDirY = 0;
	double gazeDirZ = -1;
	// real per-eye projection frusta from the HMD display component
	// ([eye][left,right,top,bottom], OpenVR raw convention: y-down
	// tangents). when valid the gaze mapping uses these — the same math
	// the runtime uses for GetEyeTrackedFoveationCenter — instead of the
	// symmetric tangent knobs.
	bool gazeProjValid = false;
	float gazeProj[2][4] = {};
	// raw gaze direction as published (before prediction and smoothing) and
	// its age at snapshot time. the swim probe fits against raw gaze: the
	// speed-adaptive smoothing lags during VOR, which would bias residuals
	// proportionally to head velocity.
	double gazeRawDirX = 0;
	double gazeRawDirY = 0;
	double gazeRawDirZ = -1;
	double gazeAgeMs = 0;
	// world-locked fixation dot direction in head space for the current
	// frame's render pose (computed in SubmitLayer from mHmdPose), and the
	// head angular velocity between successive submitted poses (deg/s)
	bool dotValid = false;
	double dotDirX = 0;
	double dotDirY = 0;
	double dotDirZ = -1;
	double headVelDegS = 0;
	// interactive distortion tuner: when active, ProcessEye highlights the
	// band being edited with a ring at tuneRingR (aspect-corrected radius
	// space, i.e. exactly where the spline knot acts), drawn only in the
	// eye(s) being edited (0 linked, 1 left, 2 right) so the eye mode is
	// readable in-headset without any text.
	bool tuneActive = false;
	double tuneRingR = 0;
	int tuneEyeMode = 0;
	// active band segment for the sector highlight: -1 = ALL (full ring),
	// 0..N-1 dims the ring outside that angular sector. count comes from
	// config.distortion.segments.
	int tuneSegIndex = -1;
	// the CURRENT band's segment count (sector span for the highlight);
	// may differ from the row count when a per-band layout is active
	int tuneSegCount = 0;
	// head orientation basis (columns = head x/y/z axes in world) from the
	// frame's submitted render pose, for the world-locked calibration grid
	bool headBasisValid = false;
	float headBasis[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
	// auxiliary calibration marker: 0 none, 2 = cross at each eye's
	// configured distortion center (center tune mode), 3 = controller tip
	// marker at auxHead* (head-space position, meters; drawn with a simple
	// per-eye parallax so it reads at roughly the right depth)
	int auxMarkerMode = 0;
	double auxHeadX = 0;
	double auxHeadY = 0;
	double auxHeadZ = -1;
};

// interpolate a spline distortion curve (monotone-ordered points assumed) at
// radius r; flat outside the covered range, identity when empty. shared by
// the lut bake and the interactive tuner's band initialization so the tuner
// starts from exactly the curve the shader was applying.
double EvaluateDistortionCurve(const std::vector<StreamFrameDistortionPoint> &points, double r);

// map a unit direction in head space to bounds-normalized viewport uv for one
// eye, using the real projection frusta when available (identical math to the
// gaze debug ring mapping) or the symmetric tangent knobs otherwise. returns
// false when the direction is behind the viewer or maps far outside the view.
// shared by the constant fill (gaze ring, pupil swim, fixation dot) and the
// swim probe logging so every consumer uses one mapping.
bool MapHeadDirToEyeUv(const FrameProcessSettings &settings, int eye,
	double dirX, double dirY, double dirZ, double &u, double &v);

// The foveal inset of a frame (SteamVR 2.19.1+ layer 2): its texture spans the
// per eye placement rectangle of the eye's full view. See LayerRouting.h.
struct FovealInset{
	vr::SharedTextureHandle_t left = 0;
	vr::SharedTextureHandle_t right = 0;
	vr::VRTextureBounds_t leftPlacement = {};
	vr::VRTextureBounds_t rightPlacement = {};
};

#ifdef _WIN32

#include <d3d11.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

class FrameProcessor{
public:
	// 2026-09-25: encoder/post-pack settings must update even when the eye
	// pass is an identity transform or Image Enhancements has been disabled.
	static void UpdateEncoderSettings(const FrameProcessSettings &settings);

	// process both eye textures of the scene layer. syncTexture is the direct
	// mode sync texture whose keyed mutex guards the frame. returns true if the
	// frame was processed, false if it was skipped (frame is still valid).
	// `foveal` (optional) is the same frame's inset: it is processed inside the
	// same sync window with the same settings, in full-view coordinates.
	bool ProcessSceneLayer(vr::SharedTextureHandle_t leftEye, vr::SharedTextureHandle_t rightEye,
		const vr::VRTextureBounds_t &leftBounds, const vr::VRTextureBounds_t &rightBounds,
		vr::SharedTextureHandle_t syncTexture, const FrameProcessSettings &settings,
		const FovealInset* foveal = nullptr, bool expectInset = false);

	// process-at-submit mode: the full-view layer was already processed for
	// this frame by ProcessSceneLayer; the inset arrives with a later
	// SubmitLayer. Not a new frame: no frame accounting, own sync window.
	bool ProcessFovealLayer(const FovealInset &foveal, vr::SharedTextureHandle_t syncTexture,
		const FrameProcessSettings &settings);

	// drop cached opened resources for a destroyed swap texture handle
	void EvictTexture(vr::SharedTextureHandle_t handle);
	// drop everything; cheap, caches repopulate
	void EvictAll();
	// size of a submitted layer texture, for the layer-verdict log lines only.
	// false when no device exists yet or the handle cannot be opened.
	bool QueryLayerSize(vr::SharedTextureHandle_t handle, uint32_t &width, uint32_t &height);

private:
	bool EnsureDevice();
	bool EnsureShaders();
	bool EnsureScratch(uint32_t width, uint32_t height, DXGI_FORMAT format, bool needOut);
	ID3D11Texture2D* OpenShared(vr::SharedTextureHandle_t handle);
	// process one eye region. slice selects the array slice for apps that
	// submit a single Texture2DArray shared by both eyes (unity single-pass
	// instanced: slice 0 = left, slice 1 = right); 0 for plain textures.
	// sourceKey identifies the source swap texture (its shared handle) for
	// the zero-copy shadow. `bounds` are the submitted bounds: the texture
	// region for the full view, the placement in the full view for the inset.
	bool ProcessEye(ID3D11Texture2D* texture, uint64_t sourceKey, const vr::VRTextureBounds_t &bounds,
		gxr::layers::LayerRole role, int eye, int slice, const FrameProcessSettings &settings);
	// both eyes of one layer (separate textures, side by side, or one array)
	bool ProcessLayerEyes(ID3D11Texture2D* left, ID3D11Texture2D* right,
		vr::SharedTextureHandle_t leftKey, vr::SharedTextureHandle_t rightKey,
		const vr::VRTextureBounds_t &leftBounds, const vr::VRTextureBounds_t &rightBounds,
		gxr::layers::LayerRole role, const FrameProcessSettings &settings);
	bool ProcessFovealEyes(const FovealInset &foveal, const FrameProcessSettings &settings);
	// publish this submission's shadows after the producing Flush
	void MarkShadowsFresh();
	// per-frame inset skip reasons, one line per reason per interval
	void NoteFovealSkip(gxr::layers::RejectReason reason);
	gxr::layers::ReasonLog fovealSkipLog;
	// radius space (height/width of the full-view region, per eye) the inset
	// must share with the full-view layer; set when that eye is processed
	float fullViewAspect[2] = {1.0f, 1.0f};
	bool fullViewAspectValid[2] = {false, false};
	// the pixel shader source declares the view mapping (a stale hlsl does not)
	bool shaderHasViewMap = false;
	// ... and the full-view fallback for samples outside the inset's texture
	bool shaderHasViewSource = false;
	// The unprocessed full view of each eye, kept only while a foveal inset is
	// expected AND the pass warps. Direct-render / copy-back tiers: the
	// full-view eye copies its layer here INSTEAD of into scratchIn (the same
	// one copy), so the inset still has the source after the layer is
	// overwritten. Zero-copy v3 leaves the layer untouched: its SRV is kept.
	struct ViewSource{
		ID3D11Texture2D* copy = nullptr;           // persistent copy target
		ID3D11ShaderResourceView* copySRV = nullptr;
		uint32_t width = 0, height = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		ID3D11ShaderResourceView* srv = nullptr;   // this frame's source (own reference)
		gxr::layers::Bounds region;                // its texture region
		bool manualSrgb = false;
		uint64_t frame = 0;                        // frameCounter it was captured in
		uint64_t lastUsedMs = 0;                   // last time the copy target was needed
	};
	ViewSource viewSource[2];
	void ReleaseViewSource(ViewSource &source, bool dropCopy);
	// frees copy targets unused for viewCopyIdleMs (warp off, inset gone). The
	// clock restarts every time a frame needs one, so a stream that alternates
	// never frees and re-allocates.
	void ReleaseIdleViewCopies();
	static constexpr uint64_t viewCopyIdleMs = 10000;
	bool EnsureViewCopy(ViewSource &source, uint32_t width, uint32_t height, DXGI_FORMAT format);
	// set by ProcessSceneLayer: this frame has (or, at submit time, probably
	// has) an inset, so the full-view eyes keep their source
	bool insetExpected = false;
	// shared array-layer handles already announced in the log (once each)
	std::set<uint64_t> loggedArrayTextures;

	std::mutex lock;
	bool deviceFailed = false;
	// consecutive frames skipped on sync acquire timeout, drives the
	// escalating timeout that breaks flash streaks under load
	int consecutiveSyncSkips = 0;

	ID3D11Device* device = nullptr;
	ID3D11DeviceContext* context = nullptr;

	// fullscreen triangle vertex shader + processing pixel shader
	ID3D11VertexShader* vertexShader = nullptr;
	ID3D11PixelShader* pixelShader = nullptr;
	ID3D11SamplerState* sampler = nullptr;
	ID3D11Buffer* constantBuffer = nullptr;
	// mtime of the hlsl file the current pixel shader was compiled from (0 = embedded fallback)
	uint64_t pixelShaderFileTime = 0;
	// last time the hlsl file mtime was checked, to avoid a stat call every frame
	uint64_t lastShaderCheckMs = 0;
	bool shaderFailed = false;

	// distortion curve lookup table, rebaked when the distortion settings change
	bool BakeLutIfNeeded(const StreamFrameConfig &config);
	ID3D11Texture2D* lutTexture = nullptr;
	ID3D11ShaderResourceView* lutSRV = nullptr;
	// serialized copy of the settings the current lut was baked from
	std::string lastLutKey = "";
	// number of curve rows in the lut texture (1, 2 or 4)
	int lutRowCount = 1;
	bool lutBaked = false;

	// dense displacement map: the control lattice from the config is
	// bicubic upsampled at bake time into a 2 slice (left/right) R32G32
	// float texture array the shader samples with one bilinear tap.
	// rebaked when the map or the gain change. dispActive false = the
	// map is empty/malformed/disabled and the shader skips the tap.
	bool BakeMapIfNeeded(const StreamFrameConfig &config);
	ID3D11Texture2D* dispTexture = nullptr;
	ID3D11ShaderResourceView* dispSRV = nullptr;
	std::string lastMapKey = "";
	bool mapBaked = false;
	bool dispActive = false;
	static const int dispTexSize = 256;

	// calibration pattern echo for the diagnostic handshake: the index
	// shown last frame and how many consecutive frames it has been shown
	int calibPatternShown = -1;
	uint32_t calibPatternFrames = 0;
	uint64_t lastDiagUpdateMs = 0;

	// scratch texture cache, keyed by size + format family. multiple sizes are
	// live simultaneously during app transitions and dashboard flattening
	// (scene frames alternate between vrcompositor's set and the app's set);
	// a single set caused ~half a GB of alloc/free per flip, under the sync
	// keyed mutex, which showed up as multi second stutter at app launches.
	struct ScratchSet{
		ID3D11Texture2D* in = nullptr;
		ID3D11ShaderResourceView* inSRV = nullptr;
		ID3D11Texture2D* out = nullptr;
		ID3D11RenderTargetView* outRTV = nullptr;
		// fxaa quality intermediate: pass 1 renders FXAA(in) here, the
		// main pass samples it. lazily created when quality mode is on.
		ID3D11Texture2D* fx = nullptr;
		ID3D11ShaderResourceView* fxSRV = nullptr;
		ID3D11RenderTargetView* fxRTV = nullptr;
		uint64_t lastUsedMs = 0;
	};
	void EnsureFxTexture(ScratchSet &set, uint32_t width, uint32_t height, DXGI_FORMAT format);
	ID3D11PixelShader* fxaaShader = nullptr;
	uint64_t fxaaShaderFileTime = 0;
	bool cfgFxaaQuality = false;
	ID3D11Texture2D* scratchFx = nullptr;
	ID3D11ShaderResourceView* scratchFxSRV = nullptr;
	ID3D11RenderTargetView* scratchFxRTV = nullptr;
	std::set<ID3D11Texture2D*> fxaaFallbackLogged;
	static constexpr size_t maxScratchSets = 4;
	static constexpr size_t maxShadowSets = gxr::layers::ShadowTable::maxEntries;
	std::map<uint64_t, ScratchSet> scratchSets;
	static void ReleaseScratchSet(ScratchSet &set);
	// deferred scratch eviction: LRU victims are moved here (map entry
	// erased immediately, resources kept alive) and released at most one
	// per frame, at least 3 frames later, AFTER ReleaseSync - never inside
	// the mutex-held processing window. drained fully on EvictAll.
	struct PendingEvict{
		ScratchSet set;
		uint64_t frame = 0;
	};
	std::vector<PendingEvict> pendingEvictions;
	void DrainPendingEvictions(bool force);
	// live-reloaded copy of streamFrame.deferredEviction, latched at frame
	// start so EnsureScratch (no settings param) can read it
	bool cfgDeferEvict = true;
	// ---- HITCHDIAG: render-side cadence instrumentation (KALDIAG analog).
	// gap between successive ProcessSceneLayer entries is the observable a
	// user feels; acquire and work times plus per-frame event tags let an
	// outlier gap self-attribute to what the PREVIOUS frame did.
	// Latched at frame start for helpers without a settings parameter.
	bool cfgHitchDiag = false;
	uint64_t cfgDebugGeneration = 0;
	static uint64_t NowUs();
	uint64_t hdLastFrameStartUs = 0;
	uint64_t hdWindowStartUs = 0;
	uint32_t hdFrames = 0;
	double hdGapSumMs = 0, hdGapMaxMs = 0;
	double hdAcqSumMs = 0, hdAcqMaxMs = 0;
	double hdWorkSumMs = 0, hdWorkMaxMs = 0;
	uint32_t hdOver16 = 0, hdOver33 = 0, hdSkips = 0;
	uint32_t hdCreates = 0, hdEvicts = 0, hdIdleBreaks = 0;
	// tags for the CURRENT frame (set by EnsureScratch / BakeLutIfNeeded /
	// EnsureShaders), rotated into prev* at frame end for attribution
	enum HitchTag : uint32_t { TagScratchCreate = 1, TagLutBake = 2, TagShaderCompile = 4, TagSyncSkip = 8 };
	uint32_t hdFrameTags = 0;
	uint32_t hdPrevTags = 0;
	double hdPrevAcqMs = 0, hdPrevWorkMs = 0;
	// one-shot HITCH line budget, re-armed with the 5 minute error re-arm
	uint32_t hdHitchLines = 0;
	// direct render path: per layer-texture RTVs (one per slice) so the
	// warped output is drawn straight into the layer, eliminating the
	// scratchOut target and the bounds copy-back. per-texture fallback if
	// the shared texture refuses an RTV (bind flags out of our control).
	std::map<ID3D11Texture2D*, std::array<ID3D11RenderTargetView*, 2>> layerRTVs;
	std::set<ID3D11Texture2D*> layerRtvFailed;
	std::set<ID3D11Texture2D*> layerPathLogged;
	ID3D11RenderTargetView* GetLayerRTV(ID3D11Texture2D* texture, int slice, DXGI_FORMAT rtvFormat);
	// release the cached RTVs/SRVs and per-texture flags of one texture
	void ReleaseTextureViews(ID3D11Texture2D* texture);
	// zero-copy v3: per-layer SRVs (the shader samples the layer DIRECTLY,
	// no scratchIn copy) and rotating shared shadow sets the warped output
	// is drawn into. vrlink's staging copy is redirected to read the fresh
	// shadow (ZeroCopy.cpp); the layer itself keeps the app's unprocessed
	// frame so every failure degrades to a passthrough flash. per-texture
	// sticky fallback mirrors the RTV fallback precedent.
	std::map<ID3D11Texture2D*, std::array<ID3D11ShaderResourceView*, 2>> layerSRVs;
	std::set<ID3D11Texture2D*> v3Failed;
	ID3D11ShaderResourceView* GetLayerSRV(ID3D11Texture2D* texture, int slice, DXGI_FORMAT srvFormat);
	// one shadow per SOURCE swap texture, keyed by its shared handle (never by
	// size: the full view, the inset and both eyes are often the same size).
	// The source swap set already rotates three textures, so a source's
	// shadow is rewritten only when that source is submitted again.
	struct ShadowSet{
		ID3D11Texture2D* tex = nullptr;
		HANDLE handle = nullptr;
		uint32_t width = 0, height = 0, arraySize = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		uint64_t lastFrame = 0;
		bool usedThisFrame = false;
	};
	std::map<uint64_t, ShadowSet> shadowSets; // key = gxr::layers::ShadowKey(source handle)
	// the layer->scratchIn copy of the current frame: the second eye of a
	// side by side layout reuses it, but only while scratchIn still holds
	// exactly that subresource (another same-size layer may have overwritten it)
	ID3D11Texture2D* scratchInOwner = nullptr;
	ID3D11Texture2D* scratchInSource = nullptr;
	UINT scratchInSub = 0;
	uint64_t scratchInFrame = 0;
	bool EnsureShadow(uint64_t sourceKey, uint32_t width, uint32_t height, DXGI_FORMAT format, uint32_t arraySize, ShadowSet*& outSet);
	void ReleaseShadowSet(ShadowSet &set);
	// drop one source's shadow (and its vrlink-side open) / all of them
	void EvictShadow(uint64_t sourceKey);
	uint64_t frameCounter = 0;
	// layer formats already reported as unsupported (log each once, not
	// against the errorCount budget, so per-game skips stay visible)
	std::set<unsigned> skippedFormats;
	// periodic re-arm of the errorCount budget so a game launched late in a
	// session still gets its 20 diagnostic lines
	uint64_t lastErrorResetMs = 0;
	// non owning aliases into the cache entry selected by the last
	// EnsureScratch call, consumed by ProcessEye
	ID3D11Texture2D* scratchIn = nullptr;      // copy of the layer texture, sampled by the shader
	ID3D11ShaderResourceView* scratchInSRV = nullptr;
	ID3D11Texture2D* scratchOut = nullptr;     // render target, copied back into the layer texture
	ID3D11RenderTargetView* scratchOutRTV = nullptr;

	// cache of opened shared resources by handle value. handles can be reused
	// after destruction, so DestroySwapTextureSet must evict.
	std::map<uint64_t, ID3D11Texture2D*> openedTextures;

	// rate limited error logging
	uint64_t errorCount = 0;
	// gaze ring state logging
	bool gazeRingWasActive = false;
	uint64_t lastGazeRingLogMs = 0;
};

#else

// non windows stub
class FrameProcessor{
public:
	static void UpdateEncoderSettings(const FrameProcessSettings &){}
	bool ProcessSceneLayer(vr::SharedTextureHandle_t, vr::SharedTextureHandle_t,
		const vr::VRTextureBounds_t &, const vr::VRTextureBounds_t &,
		vr::SharedTextureHandle_t, const FrameProcessSettings &, const FovealInset* = nullptr, bool = false){ return false; }
	bool ProcessFovealLayer(const FovealInset &, vr::SharedTextureHandle_t, const FrameProcessSettings &){ return false; }
	void EvictTexture(vr::SharedTextureHandle_t){}
	void EvictAll(){}
	bool QueryLayerSize(vr::SharedTextureHandle_t, uint32_t &, uint32_t &){ return false; }
};

#endif
