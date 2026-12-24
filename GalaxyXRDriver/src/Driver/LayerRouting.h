#pragma once
// Pure layer routing rules for direct mode frames. No D3D, OpenVR or driver
// state: everything here is a plain function or small value type so the
// production rules can be exercised by GalaxyXRDriver/tests/LayerRoutingTest.cpp.
//
// Frame shape this models (observed in a SteamVR 2.19.1 vrserver log on vrlink):
//   layer 1  full view, bounds (0 0 1 1)
//   layer 2  fovea inset, bounds = where the inset sits in the full view
//            (moves with gaze, e.g. 0.419 0.358 0.840 0.718), separate texture
// The working assumption is that on the fovea layer `bounds` is the PLACEMENT
// of the inset in the eye's full view rather than a valid sub-rectangle of its
// texture (evidence and its limits in the comment on FovealViewMap()). Older
// SteamVR builds mostly submit only layer 1, but a two-layer frame is not
// specific to 2.19.1: some 2.17.10 and 2.18.4 heartbeats also show
// layersThisFrame=2, so the layer count never identifies an inset.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace gxr {
namespace layers {

struct Bounds {
	float uMin = 0.0f, vMin = 0.0f, uMax = 1.0f, vMax = 1.0f;
};

struct EyeSubmission {
	uint64_t texture = 0;
	uint64_t depth = 0;
	Bounds bounds;
};

// Fields of one SubmitLayer call that identify a layer. Copied out of
// SubmitLayerPerEye_t by the caller so this header needs no OpenVR types.
struct LayerSubmission {
	EyeSubmission eye[2];
	float pose[12] = {};          // mHmdPose, row major 3x4
	float predictSeconds = 0.0f;  // flHmdPosePredictionTimeInSecondsFromNow
};

enum class LayerRole { Full, Foveal, Unidentified };

enum class RejectReason {
	None = 0,
	NoFullLayer,       // a later layer arrived but layer 1 was not a usable full view
	DuplicateFoveal,   // a second foveal candidate in one frame
	MissingTexture,    // a texture handle is 0
	SharedTexture,     // shares a handle with the full-view layer
	EyeLayoutMismatch, // one-texture-for-both-eyes differs from the full-view layer
	BoundsInvalid,     // non-finite, empty, or entirely outside the view
	BoundsNotPartial,  // covers the whole view: a full quad, not an inset
	PoseMismatch,      // rendered with a different head pose than layer 1
	// processing-side reasons: the layer was identified but cannot be drawn
	ShaderWithoutViewMap, // pixel shader file predates the view mapping (stale hlsl)
	FullViewNotProcessed, // the inset needs the full-view layer's radius space first
	SharedInsetTexture,   // one non-array texture for both eyes: per-eye regions unknown
	// processing-side notes: the inset IS drawn, but its warped edge cannot
	// sample the full view and repeats the inset's edge row there
	ShaderWithoutViewSource, // pixel shader file predates the full-view edge source
	ViewSourceMissing,       // no unprocessed full view was kept for this eye/frame
	Count
};

struct Classification {
	LayerRole role = LayerRole::Unidentified;
	RejectReason reason = RejectReason::None;
	// largest |element difference| between this layer's head pose and the
	// full-view layer's (-1 until a full-view layer exists): logged with every
	// verdict so a wrong tolerance is visible
	float poseDelta = -1.0f;
};

inline const char* ReasonText(RejectReason reason){
	switch(reason){
		case RejectReason::None: return "none";
		case RejectReason::NoFullLayer: return "no full-view layer earlier in the frame";
		case RejectReason::DuplicateFoveal: return "second foveal candidate in one frame";
		case RejectReason::MissingTexture: return "texture handle is 0";
		case RejectReason::SharedTexture: return "shares a texture with the full-view layer";
		case RejectReason::EyeLayoutMismatch: return "eye texture layout differs from the full-view layer";
		case RejectReason::BoundsInvalid: return "bounds are not a usable rectangle";
		case RejectReason::BoundsNotPartial: return "bounds cover the whole view";
		case RejectReason::PoseMismatch: return "head pose differs from the full-view layer";
		case RejectReason::ShaderWithoutViewMap: return "pixel shader has no view mapping (stale vrlink_layer_ps.hlsl?)";
		case RejectReason::FullViewNotProcessed: return "the full-view layer of this eye was not processed";
		case RejectReason::SharedInsetTexture: return "the inset is one non-array texture shared by both eyes (no slices): its per-eye regions are unknown";
		case RejectReason::ShaderWithoutViewSource: return "pixel shader has no full-view edge source (stale vrlink_layer_ps.hlsl?): the inset edge repeats where the warp leaves it";
		case RejectReason::ViewSourceMissing: return "no unprocessed full view kept for this eye this frame: the inset edge repeats where the warp leaves it";
		default: return "unknown";
	}
}

// Tolerance for "same render". Both layers of one frame carry the pose the
// compositor predicted once, so a real foveal layer matches exactly; the slack
// only absorbs float noise.
//
// flHmdPosePredictionTimeInSecondsFromNow is deliberately NOT a test. It is
// relative to the moment of the submit, so two layers of one frame differ by
// however long the first SubmitLayer took (including our own process-at-submit
// work): a tolerance tight enough to mean "same render" rejects real insets
// after a slow layer 1, and a loose one separates nothing the absolute pose
// does not already separate. mHmdPose is the absolute pose both layers were
// rendered with; it is the identity of the render. Both predictions are logged
// with every verdict (FrameComponentShim) should that ever need revisiting.
constexpr float poseTolerance = 1e-4f;
// Fraction of the view the inset may cover before it counts as a full quad.
constexpr float fullCoverageSpan = 0.999f;

inline bool Finite(float v){ return std::isfinite(v); }

inline float MaxPoseDifference(const float (&a)[12], const float (&b)[12]){
	float worst = 0.0f;
	for(int i = 0; i < 12; i++){
		float d = std::fabs(a[i] - b[i]);
		if(std::isnan(d)){ return d; } // NaN is sticky: a NaN pose never matches
		if(d > worst){ worst = d; }
	}
	return worst;
}

// An inset placement: finite, non-empty, no larger than the view, and
// overlapping the view. It may hang over a view edge (gaze near the edge).
inline bool PlacementUsable(const Bounds &b){
	if(!Finite(b.uMin) || !Finite(b.vMin) || !Finite(b.uMax) || !Finite(b.vMax)){ return false; }
	if(!(b.uMax > b.uMin) || !(b.vMax > b.vMin)){ return false; }
	if(b.uMax - b.uMin > 1.0f + 1e-4f || b.vMax - b.vMin > 1.0f + 1e-4f){ return false; }
	if(b.uMax <= 0.0f || b.vMax <= 0.0f || b.uMin >= 1.0f || b.vMin >= 1.0f){ return false; }
	return true;
}

inline bool CoversWholeView(const Bounds &b){
	return (b.uMax - b.uMin) >= fullCoverageSpan && (b.vMax - b.vMin) >= fullCoverageSpan;
}

// State of one frame's layer stack. Reset at Present.
struct FrameLayers {
	int submitted = 0;
	bool haveFull = false;
	bool haveFoveal = false;
	LayerSubmission full;
};

inline void ResetFrame(FrameLayers &frame){ frame = FrameLayers(); }

// Classify the next layer of the frame and record it. Layer 1 is always the
// full view (today's behaviour, including shared side by side textures). A
// later layer is foveal only when every positive test passes; anything else is
// Unidentified and must be forwarded untouched.
inline Classification ClassifyLayer(FrameLayers &frame, const LayerSubmission &layer){
	Classification result;
	frame.submitted++;
	if(frame.submitted == 1){
		frame.full = layer;
		frame.haveFull = true;
		result.role = LayerRole::Full;
		return result;
	}
	auto reject = [&](RejectReason reason){
		result.role = LayerRole::Unidentified;
		result.reason = reason;
		return result;
	};
	if(!frame.haveFull){ return reject(RejectReason::NoFullLayer); }
	const LayerSubmission &full = frame.full;
	result.poseDelta = MaxPoseDifference(layer.pose, full.pose);
	if(frame.haveFoveal){ return reject(RejectReason::DuplicateFoveal); }
	for(int eye = 0; eye < 2; eye++){
		if(layer.eye[eye].texture == 0){ return reject(RejectReason::MissingTexture); }
		for(int other = 0; other < 2; other++){
			if(layer.eye[eye].texture == full.eye[other].texture){ return reject(RejectReason::SharedTexture); }
		}
	}
	const bool fullOneTexture = full.eye[0].texture == full.eye[1].texture;
	const bool layerOneTexture = layer.eye[0].texture == layer.eye[1].texture;
	if(fullOneTexture != layerOneTexture){ return reject(RejectReason::EyeLayoutMismatch); }
	for(int eye = 0; eye < 2; eye++){
		if(!PlacementUsable(layer.eye[eye].bounds)){ return reject(RejectReason::BoundsInvalid); }
		if(CoversWholeView(layer.eye[eye].bounds)){ return reject(RejectReason::BoundsNotPartial); }
	}
	if(!(result.poseDelta <= poseTolerance)){ return reject(RejectReason::PoseMismatch); }
	frame.haveFoveal = true;
	result.role = LayerRole::Foveal;
	return result;
}

// ---------------------------------------------------------------------------
// Coordinates. "view" = the eye's full-view uv, the space the gaze mapping,
// distortion centre, alignment, displacement map and every overlay use.
// "layer" = uv inside the layer's own texture region.
// ---------------------------------------------------------------------------

struct ViewMap {
	float originU = 0.0f, originV = 0.0f;
	float scaleU = 1.0f, scaleV = 1.0f;
};

inline ViewMap IdentityViewMap(){ return ViewMap(); }

// Fovea layer: its texture is ASSUMED to span `placement` of the eye's view.
// What supports that, and what does not: in the observed log the left-eye
// placements (0.419 0.358 0.840 0.718) and (0.466 0.174 0.934 0.575),
// multiplied by the left-eye frustum span (2.2367 x 2.6130 tangents, raw
// projection in the same log), give 0.942 x 0.941 and 1.047 x 1.048 tangents:
// square in tangent space at two different sizes, centred near the optical
// axis. With an inset texture of the same 1536x1536 size as the full view
// that makes "placement" the likely reading. It is not proven: square tangents
// alone do not exclude a texture sub-rectangle, and the OpenVR header
// documents bounds as the valid texture region. The next log's `layer N of
// frame M identified as the foveal inset` line (placements, both layers'
// projections, texture sizes) is what confirms or refutes it.
inline ViewMap FovealViewMap(const Bounds &placement){
	ViewMap map;
	map.originU = placement.uMin;
	map.originV = placement.vMin;
	map.scaleU = placement.uMax - placement.uMin;
	map.scaleV = placement.vMax - placement.vMin;
	return map;
}

// Texture region that holds image content for a layer: the submitted bounds
// for the full view (unchanged behaviour), the whole texture for the inset.
inline Bounds TextureRegion(LayerRole role, const Bounds &submitted){
	return role == LayerRole::Foveal ? Bounds() : submitted;
}

inline ViewMap ViewMapFor(LayerRole role, const Bounds &submitted){
	return role == LayerRole::Foveal ? FovealViewMap(submitted) : IdentityViewMap();
}

// height/width of a layer's region in pixels: the isotropic radius space the
// distortion uses. Always taken from the FULL-view layer of the eye.
inline float RegionAspect(uint32_t width, uint32_t height, const Bounds &region){
	float regionU = region.uMax - region.uMin;
	float regionV = region.vMax - region.vMin;
	if(regionU == 0.0f){ regionU = 1.0f; }
	if(regionV == 0.0f){ regionV = 1.0f; }
	return width != 0 ? (float)((double)height * regionV / ((double)width * regionU)) : 1.0f;
}

// ---------------------------------------------------------------------------
// Shadow identity. A shadow image belongs to ONE source swap texture, keyed by
// its shared handle, never by size: two equal-sized layers (full + fovea, left
// + right) must not land on the same shadow.
// ---------------------------------------------------------------------------

// 0 = identity unknown: the caller must pass the frame through untouched.
// Legacy shared handles carry 32 significant bits, so the sign-extended and
// zero-extended forms (SubmitLayer's uint64 vs a HANDLE) are one identity.
inline uint64_t ShadowKey(uint64_t sharedHandle){
	if((sharedHandle >> 32) == 0xFFFFFFFFull){ sharedHandle &= 0xFFFFFFFFull; }
	return sharedHandle;
}
inline bool ShadowKeyKnown(uint64_t key){ return key != 0; }

class ShadowTable{
public:
	static constexpr size_t maxEntries = 16;
	// freshness window for a processed shadow, seconds
	static constexpr double freshWindow = 0.15;

	enum class Lookup { Hit, UnknownKey, NoEntry, Stale, NoHandle };

	struct PublishResult {
		bool registered = false;    // new key or changed handle
		bool replaced = false;      // key existed with another handle
		bool evicted = false;       // capacity eviction happened
		uint64_t evictedKey = 0;
	};

	PublishResult Publish(uint64_t key, void* handle){
		PublishResult result;
		if(!ShadowKeyKnown(key)){ return result; }
		auto found = entries.find(key);
		if(found == entries.end()){
			if(entries.size() >= maxEntries){
				auto victim = entries.begin();
				for(auto it = entries.begin(); it != entries.end(); ++it){
					if(it->second.touched < victim->second.touched){ victim = it; }
				}
				result.evicted = true;
				result.evictedKey = victim->first;
				entries.erase(victim);
			}
			Entry entry;
			entry.handle = handle;
			entry.touched = ++clock;
			entries[key] = entry;
			result.registered = true;
			return result;
		}
		found->second.touched = ++clock;
		if(found->second.handle != handle){
			found->second.handle = handle;
			found->second.fresh = false;
			result.registered = true;
			result.replaced = true;
		}
		return result;
	}

	// a new frame was submitted for this source: any older shadow is stale
	void Invalidate(uint64_t key){
		auto found = entries.find(key);
		if(found != entries.end()){ found->second.fresh = false; }
	}

	void MarkFresh(uint64_t key, double now){
		auto found = entries.find(key);
		if(found == entries.end()){ return; }
		found->second.fresh = true;
		found->second.freshTime = now;
		found->second.touched = ++clock;
	}

	Lookup Find(uint64_t key, double now, void *&handle) const {
		handle = nullptr;
		if(!ShadowKeyKnown(key)){ return Lookup::UnknownKey; }
		auto found = entries.find(key);
		if(found == entries.end()){ return Lookup::NoEntry; }
		const Entry &entry = found->second;
		if(!entry.fresh || now - entry.freshTime > freshWindow){ return Lookup::Stale; }
		if(!entry.handle){ return Lookup::NoHandle; }
		handle = entry.handle;
		return Lookup::Hit;
	}

	bool Evict(uint64_t key){ return entries.erase(key) != 0; }
	void EvictAll(){ entries.clear(); }
	size_t Size() const { return entries.size(); }
	bool Contains(uint64_t key) const { return entries.find(key) != entries.end(); }

private:
	struct Entry {
		void* handle = nullptr;
		bool fresh = false;
		double freshTime = 0.0;
		uint64_t touched = 0;
	};
	std::map<uint64_t, Entry> entries;
	uint64_t clock = 0;
};

// ---------------------------------------------------------------------------
// Swap texture sets. DestroySwapTextureSet receives ONE handle of the set's
// three, so every cache keyed by a handle must drop all siblings.
// ---------------------------------------------------------------------------

class SwapSetRegistry{
public:
	static constexpr size_t maxSets = 64;

	// Handles of a newly created set. Any recorded set sharing a handle is a
	// reused handle value and is dropped first. Returns the dropped sets'
	// handles so the caller can evict their caches.
	std::vector<uint64_t> Add(uint32_t pid, const uint64_t (&handles)[3]){
		std::vector<uint64_t> dropped;
		for(auto it = sets.begin(); it != sets.end();){
			bool overlap = false;
			for(uint64_t h : handles){
				if(h == 0){ continue; }
				for(uint64_t m : it->handles){ if(m == h){ overlap = true; } }
			}
			if(overlap){
				for(uint64_t m : it->handles){ if(m != 0){ dropped.push_back(m); } }
				it = sets.erase(it);
			}else{
				++it;
			}
		}
		if(sets.size() >= maxSets){
			for(uint64_t m : sets.front().handles){ if(m != 0){ dropped.push_back(m); } }
			sets.erase(sets.begin());
		}
		Set set;
		set.pid = pid;
		for(int i = 0; i < 3; i++){ set.handles[i] = handles[i]; }
		sets.push_back(set);
		return dropped;
	}

	// DestroyAllSwapTextureSets(pid): the handles of every set that process
	// created, and only those; other processes' sets stay registered.
	std::vector<uint64_t> RemoveProcess(uint32_t pid){
		std::vector<uint64_t> members;
		for(auto it = sets.begin(); it != sets.end();){
			if(it->pid == pid){
				for(uint64_t m : it->handles){ if(m != 0){ members.push_back(m); } }
				it = sets.erase(it);
			}else{
				++it;
			}
		}
		return members;
	}

	// Handles to evict for a destroy of `anyHandle`: the whole recorded set,
	// or just the handle itself when the set was never recorded.
	std::vector<uint64_t> Remove(uint64_t anyHandle){
		std::vector<uint64_t> members;
		for(auto it = sets.begin(); it != sets.end(); ++it){
			bool hit = false;
			for(uint64_t m : it->handles){ if(m == anyHandle){ hit = true; } }
			if(hit){
				for(uint64_t m : it->handles){ if(m != 0){ members.push_back(m); } }
				sets.erase(it);
				return members;
			}
		}
		members.push_back(anyHandle);
		return members;
	}

	size_t Size() const { return sets.size(); }

private:
	struct Set { uint32_t pid = 0; uint64_t handles[3] = {}; };
	std::vector<Set> sets;
};

// ---------------------------------------------------------------------------
// Rate limit for pass-through reasons: one line per reason per interval.
// ---------------------------------------------------------------------------

class ReasonLog{
public:
	// Returns true when a line for this reason may be logged now.
	bool Allow(RejectReason reason, double nowSeconds, double intervalSeconds = 10.0){
		size_t i = (size_t)reason;
		if(i >= (size_t)RejectReason::Count){ return false; }
		if(seen[i] && nowSeconds - last[i] < intervalSeconds){ return false; }
		seen[i] = true;
		last[i] = nowSeconds;
		return true;
	}

private:
	bool seen[(size_t)RejectReason::Count] = {};
	double last[(size_t)RejectReason::Count] = {};
};

} // namespace layers
} // namespace gxr
