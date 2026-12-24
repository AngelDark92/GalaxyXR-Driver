// Layer routing rules (LayerRouting.h): which submitted layer is the full view,
// which is the foveal inset, how the inset maps into full-view coordinates, and
// how shadows are keyed and evicted. Pure logic: no GPU, SteamVR or OpenVR.
// Handles and bounds below are the values of a SteamVR 2.19.1 vrlink log.
#include "LayerRouting.h"
#include <cmath>
#include <iostream>
#include <string>

using namespace gxr::layers;

namespace {
int checks = 0;
int failures = 0;

void Check(bool condition, const char* description){
	++checks;
	if(!condition){
		++failures;
		std::cerr << "FAIL: " << description << '\n';
	}
}

bool Near(float a, float b, float eps = 1e-5f){ return std::fabs(a - b) <= eps; }

const float identityPose[12] = { 1, 0, 0, 0.01f, 0, 1, 0, 1.6f, 0, 0, 1, -0.02f };

// one swap set per (layer, eye), three rotating textures each, as in the log:
// set 1/2 = full view L/R, set 3/4 = inset L/R
const uint64_t setHandles[4][3] = {
	{ 0x80002d82, 0xc0002402, 0x80003c02 },
	{ 0xc00030c2, 0x400015c2, 0xc0001482 },
	{ 0x40002902, 0x80002682, 0xc0003582 },
	{ 0xc0001f82, 0x40003442, 0x40003202 },
};

LayerSubmission Full(int frame){
	LayerSubmission layer;
	layer.eye[0].texture = setHandles[0][frame % 3];
	layer.eye[1].texture = setHandles[1][frame % 3];
	for(int i = 0; i < 12; i++){ layer.pose[i] = identityPose[i]; }
	layer.predictSeconds = 0.0311f;
	return layer;
}

LayerSubmission Fovea(int frame, Bounds left = { 0.419f, 0.358f, 0.840f, 0.718f },
		Bounds right = { 0.160f, 0.358f, 0.581f, 0.718f }){
	LayerSubmission layer = Full(frame);
	layer.eye[0].texture = setHandles[2][frame % 3];
	layer.eye[1].texture = setHandles[3][frame % 3];
	layer.eye[0].bounds = left;
	layer.eye[1].bounds = right;
	return layer;
}

// a dashboard-like second layer: own textures, full bounds
LayerSubmission Dashboard(int frame){
	LayerSubmission layer = Full(frame);
	layer.eye[0].texture = 0x11110001;
	layer.eye[1].texture = 0x11110002;
	return layer;
}

void TestSingleLayer(){
	FrameLayers frame;
	Classification c = ClassifyLayer(frame, Full(0));
	Check(c.role == LayerRole::Full && c.reason == RejectReason::None, "one layer: the first layer is the full view");
	Check(!frame.haveFoveal, "one layer: no foveal layer is recorded");
	// shared side by side texture with partial bounds still counts as the full view layer
	FrameLayers sbs;
	LayerSubmission shared = Full(0);
	shared.eye[1].texture = shared.eye[0].texture;
	shared.eye[0].bounds = { 0.0f, 0.0f, 0.5f, 1.0f };
	shared.eye[1].bounds = { 0.5f, 0.0f, 1.0f, 1.0f };
	Check(ClassifyLayer(sbs, shared).role == LayerRole::Full, "one layer: side by side texture with partial bounds stays the full view");
}

void TestFullPlusFovea(){
	FrameLayers frame;
	ClassifyLayer(frame, Full(1));
	Classification c = ClassifyLayer(frame, Fovea(1));
	Check(c.role == LayerRole::Foveal, "full + fovea of the same 1536 size is identified as the inset");
	Check(frame.haveFoveal, "the frame records its inset");
	// both identified layers keep their own textures: nothing is shared
	LayerSubmission f = Fovea(1);
	Check(f.eye[0].texture != Full(1).eye[0].texture && f.eye[1].texture != Full(1).eye[1].texture,
		"the inset uses its own textures");
	// the foveal layer cannot be classified as foveal twice
	Check(ClassifyLayer(frame, Fovea(1)).reason == RejectReason::DuplicateFoveal, "a second inset candidate in one frame is not identified");
}

void TestFullPlusDashboard(){
	FrameLayers frame;
	ClassifyLayer(frame, Full(0));
	Classification c = ClassifyLayer(frame, Dashboard(0));
	Check(c.role == LayerRole::Unidentified && c.reason == RejectReason::BoundsNotPartial,
		"full + dashboard quad with full bounds is left untouched");

	// a partial-bounds second layer with another pose is still not the inset
	FrameLayers moved;
	ClassifyLayer(moved, Full(0));
	LayerSubmission quad = Fovea(0);
	quad.pose[3] += 0.25f;
	Check(ClassifyLayer(moved, quad).reason == RejectReason::PoseMismatch, "partial bounds with another head pose is not the inset");

	// the prediction time is relative to each submit, so a slow layer 1 shifts
	// it: the identical pose alone identifies the render (LayerRouting.h)
	FrameLayers timed;
	ClassifyLayer(timed, Full(0));
	LayerSubmission late = Fovea(0);
	late.predictSeconds += 0.01f;
	Check(ClassifyLayer(timed, late).role == LayerRole::Foveal, "a later submit with the same pose is still the inset");

	// the verdict reports how far the pose was from layer 1
	FrameLayers measured;
	ClassifyLayer(measured, Full(0));
	LayerSubmission shifted = Fovea(0);
	shifted.pose[3] += 0.25f;
	Classification verdict = ClassifyLayer(measured, shifted);
	Check(verdict.reason == RejectReason::PoseMismatch && std::fabs(verdict.poseDelta - 0.25f) < 1e-5f,
		"a pose rejection carries the measured delta");
	FrameLayers nanPose;
	ClassifyLayer(nanPose, Full(0));
	LayerSubmission nanLayer = Fovea(0);
	nanLayer.pose[5] = NAN;
	nanLayer.pose[11] += 1.0f; // a finite difference after the NaN must not mask it
	Check(ClassifyLayer(nanPose, nanLayer).reason == RejectReason::PoseMismatch, "a NaN pose never matches");

	FrameLayers sharedTex;
	ClassifyLayer(sharedTex, Full(0));
	LayerSubmission reuse = Fovea(0);
	reuse.eye[0].texture = Full(0).eye[0].texture;
	Check(ClassifyLayer(sharedTex, reuse).reason == RejectReason::SharedTexture, "a layer sharing a texture with the full view is not the inset");

	FrameLayers zero;
	ClassifyLayer(zero, Full(0));
	LayerSubmission empty = Fovea(0);
	empty.eye[1].texture = 0;
	Check(ClassifyLayer(zero, empty).reason == RejectReason::MissingTexture, "a missing texture is not the inset");

	FrameLayers layout;
	ClassifyLayer(layout, Full(0));
	LayerSubmission array = Fovea(0);
	array.eye[1].texture = array.eye[0].texture;
	Check(ClassifyLayer(layout, array).reason == RejectReason::EyeLayoutMismatch, "one texture for both eyes against a two texture full view is not the inset");

	const Bounds bad[] = {
		{ 0.5f, 0.5f, 0.5f, 0.9f }, { 0.6f, 0.2f, 0.4f, 0.9f },
		{ NAN, 0.2f, 0.4f, 0.9f }, { 1.2f, 0.2f, 1.6f, 0.9f }, { -0.5f, 0.2f, -0.1f, 0.9f },
		{ -0.2f, 0.0f, 1.3f, 0.5f },
	};
	for(const Bounds &b : bad){
		FrameLayers frameBad;
		ClassifyLayer(frameBad, Full(0));
		LayerSubmission layer = Fovea(0, b, b);
		Check(ClassifyLayer(frameBad, layer).reason == RejectReason::BoundsInvalid, "unusable bounds are not the inset");
	}
	// a layer that arrives before any full view cannot be classified as an inset
	FrameLayers orphan;
	orphan.submitted = 1; // layer 1 was never recorded
	Check(ClassifyLayer(orphan, Fovea(0)).reason == RejectReason::NoFullLayer, "an inset without a full view is not identified");
}

void TestFullFoveaDashboard(){
	FrameLayers frame;
	Check(ClassifyLayer(frame, Full(2)).role == LayerRole::Full, "stack: layer 1 full view");
	Check(ClassifyLayer(frame, Fovea(2)).role == LayerRole::Foveal, "stack: layer 2 inset");
	Classification dash = ClassifyLayer(frame, Dashboard(2));
	Check(dash.role == LayerRole::Unidentified, "stack: layer 3 dashboard quad is left untouched");
	// a dashboard that arrives BEFORE the inset does not consume the inset slot
	FrameLayers reversed;
	ClassifyLayer(reversed, Full(2));
	Check(ClassifyLayer(reversed, Dashboard(2)).role == LayerRole::Unidentified, "stack reversed: dashboard first is untouched");
	Check(ClassifyLayer(reversed, Fovea(2)).role == LayerRole::Foveal, "stack reversed: the inset after a dashboard is still identified");
	// a layer count of two is not enough on its own (2.17/2.18 heartbeats show two layers)
	FrameLayers count;
	ClassifyLayer(count, Full(2));
	Check(ClassifyLayer(count, Dashboard(2)).role != LayerRole::Foveal, "two layers alone do not imply an inset");
}

void TestMovingBounds(){
	const Bounds samples[][2] = {
		{ { 0.419f, 0.358f, 0.840f, 0.718f }, { 0.160f, 0.358f, 0.581f, 0.718f } },
		{ { 0.466f, 0.174f, 0.934f, 0.575f }, { 0.150f, 0.174f, 0.600f, 0.575f } },
		{ { -0.05f, 0.30f, 0.37f, 0.66f }, { 0.00f, 0.30f, 0.42f, 0.66f } }, // hangs over the left edge
		{ { 0.70f, 0.70f, 1.12f, 1.06f }, { 0.55f, 0.70f, 0.97f, 1.06f } },  // hangs over the bottom right
	};
	for(int i = 0; i < 4; i++){
		FrameLayers frame;
		ClassifyLayer(frame, Full(i));
		Classification c = ClassifyLayer(frame, Fovea(i, samples[i][0], samples[i][1]));
		Check(c.role == LayerRole::Foveal, "moving bounds: every placement is identified frame after frame");
	}
	// the frame state is per frame: the previous frame's inset never carries over
	FrameLayers frame;
	ClassifyLayer(frame, Full(0));
	ClassifyLayer(frame, Fovea(0));
	ResetFrame(frame);
	Check(frame.submitted == 0 && !frame.haveFoveal && !frame.haveFull, "frame reset clears the layer stack");
	Check(ClassifyLayer(frame, Full(1)).role == LayerRole::Full, "after a reset layer 1 is the full view again");
}

void TestRegions(){
	// the helpers ProcessEye calls to place a layer: the full view keeps its
	// submitted region and the identity map, the inset uses its whole texture
	// and maps through its placement. How those maps move pixels is proven on
	// the real shader by LayerWarpTest, not re-derived here.
	const Bounds placement = { 0.419f, 0.358f, 0.840f, 0.718f };
	ViewMap full = ViewMapFor(LayerRole::Full, Bounds());
	ViewMap inset = ViewMapFor(LayerRole::Foveal, placement);
	Check(full.originU == 0 && full.originV == 0 && full.scaleU == 1 && full.scaleV == 1, "full view map is the identity");
	Check(Near(inset.originU, 0.419f) && Near(inset.originV, 0.358f) && Near(inset.scaleU, 0.421f) && Near(inset.scaleV, 0.360f),
		"inset map is its placement");
	Bounds region = TextureRegion(LayerRole::Foveal, placement);
	Check(region.uMin == 0 && region.vMin == 0 && region.uMax == 1 && region.vMax == 1, "inset texture region is the whole texture");
	region = TextureRegion(LayerRole::Full, { 0.0f, 0.0f, 0.5f, 1.0f });
	Check(region.uMax == 0.5f, "full view keeps its submitted texture region");
	// radius space: taken from the full-view layer for both layers
	Check(Near(RegionAspect(1536, 1536, Bounds()), 1.0f), "square full view aspect is 1");
	Check(Near(RegionAspect(3000, 1500, { 0.0f, 0.0f, 0.5f, 1.0f }), 1.0f), "side by side half region aspect is 1");
	Check(Near(RegionAspect(0, 1500, Bounds()), 1.0f), "zero width aspect is guarded");
}

void TestShadowKeys(){
	Check(ShadowKey(0) == 0 && !ShadowKeyKnown(ShadowKey(0)), "handle 0 is an unknown identity");
	Check(ShadowKey(0xFFFFFFFFC0002942ull) == ShadowKey(0xC0002942ull), "sign and zero extended legacy handles are one identity");
	Check(ShadowKey(0xC0002402ull) != ShadowKey(0x80002682ull), "different handles are different identities");

	// two equal-sized layers get their own shadow: the full view's and the inset's
	ShadowTable table;
	void* fullShadow = (void*)0x1000;
	void* insetShadow = (void*)0x2000;
	const uint64_t fullKey = ShadowKey(setHandles[0][1]);
	const uint64_t insetKey = ShadowKey(setHandles[2][1]);
	table.Publish(fullKey, fullShadow);
	table.Publish(insetKey, insetShadow);
	table.MarkFresh(fullKey, 10.0);
	table.MarkFresh(insetKey, 10.0);
	void* got = nullptr;
	Check(table.Find(fullKey, 10.01, got) == ShadowTable::Lookup::Hit && got == fullShadow, "full view reads its own shadow");
	Check(table.Find(insetKey, 10.01, got) == ShadowTable::Lookup::Hit && got == insetShadow, "inset reads its own shadow, never the full view's");
	Check(table.Find(0, 10.01, got) == ShadowTable::Lookup::UnknownKey && got == nullptr, "unknown identity passes through");
	Check(table.Find(ShadowKey(0x99999999ull), 10.01, got) == ShadowTable::Lookup::NoEntry, "an unregistered source passes through");
	Check(table.Find(fullKey, 10.0 + ShadowTable::freshWindow + 0.01, got) == ShadowTable::Lookup::Stale, "a shadow older than the window is stale");
	table.Invalidate(fullKey);
	Check(table.Find(fullKey, 10.01, got) == ShadowTable::Lookup::Stale, "an invalidated shadow is stale");
	Check(table.Find(insetKey, 10.01, got) == ShadowTable::Lookup::Hit, "invalidating one source leaves the other fresh");
	// re-registered handle: the old image is no longer valid
	table.MarkFresh(fullKey, 11.0);
	auto again = table.Publish(fullKey, (void*)0x3000);
	Check(again.registered && again.replaced, "a changed shadow handle is reported as replaced");
	Check(table.Find(fullKey, 11.01, got) == ShadowTable::Lookup::Stale, "a re-registered shadow starts stale");
	Check(!table.Publish(fullKey, (void*)0x3000).registered, "publishing the same handle again changes nothing");
	Check(!table.Publish(0, (void*)0x1).registered && table.Size() == 2, "publishing an unknown identity is refused");
	Check(table.Evict(fullKey) && !table.Contains(fullKey) && table.Find(fullKey, 11.01, got) == ShadowTable::Lookup::NoEntry,
		"an evicted source passes through");
	table.EvictAll();
	Check(table.Size() == 0, "evict all empties the table");
}

void TestSwapRotation(){
	// 4 swap sets x 3 rotating textures. each frame submits one texture per set.
	ShadowTable table;
	double now = 100.0;
	for(int frame = 0; frame < 9; frame++){
		now += 0.011;
		uint64_t current[4];
		for(int set = 0; set < 4; set++){
			current[set] = ShadowKey(setHandles[set][frame % 3]);
			table.Invalidate(current[set]);
			table.Publish(current[set], (void*)(uintptr_t)(0x10000 + set * 0x100 + frame % 3));
		}
		bool skipThisFrame = frame == 5; // sync timeout: nothing processed
		if(!skipThisFrame){
			for(int set = 0; set < 4; set++){ table.MarkFresh(current[set], now); }
		}
		now += 0.001;
		for(int set = 0; set < 4; set++){
			void* handle = nullptr;
			auto found = table.Find(current[set], now, handle);
			if(skipThisFrame){
				// the same source's older shadow (3 frames ago) is still inside the
				// freshness window; it must not be shipped for this frame
				Check(found == ShadowTable::Lookup::Stale, "a skipped frame never ships the shadow of an older frame");
			}else{
				Check(found == ShadowTable::Lookup::Hit && handle == (void*)(uintptr_t)(0x10000 + set * 0x100 + frame % 3),
					"every rotated source reads its own freshly processed shadow");
			}
		}
	}
	Check(table.Size() == 12, "4 sets x 3 rotating textures track exactly 12 shadows");
}

void TestBoundedAndEvicted(){
	ShadowTable table;
	for(uint64_t i = 1; i <= 40; i++){
		auto result = table.Publish(ShadowKey(0x1000 + i), (void*)(uintptr_t)(0x100 + i));
		table.MarkFresh(ShadowKey(0x1000 + i), 1.0);
		if(i > ShadowTable::maxEntries){
			Check(result.evicted && result.evictedKey == ShadowKey(0x1000 + i - ShadowTable::maxEntries),
				"beyond capacity the least recently used source is evicted");
		}
	}
	Check(table.Size() == ShadowTable::maxEntries, "the shadow table stays bounded");
	void* handle = nullptr;
	Check(table.Find(ShadowKey(0x1001), 1.0, handle) == ShadowTable::Lookup::NoEntry, "an evicted old source is gone");
	Check(table.Find(ShadowKey(0x1000 + 40), 1.0, handle) == ShadowTable::Lookup::Hit, "the newest source is kept");

	// DestroySwapTextureSet names one handle of three; all three go
	SwapSetRegistry sets;
	Check(sets.Add(100, setHandles[0]).empty(), "a new swap set drops nothing");
	Check(sets.Add(200, setHandles[1]).empty(), "a second swap set drops nothing");
	ShadowTable shadows;
	for(int set = 0; set < 2; set++){
		for(int i = 0; i < 3; i++){
			shadows.Publish(ShadowKey(setHandles[set][i]), (void*)(uintptr_t)(0x500 + set * 3 + i));
		}
	}
	std::vector<uint64_t> members = sets.Remove(setHandles[0][2]);
	Check(members.size() == 3, "destroying one handle names the whole set");
	for(uint64_t m : members){ shadows.Evict(ShadowKey(m)); }
	bool siblingsGone = true;
	for(int i = 0; i < 3; i++){ siblingsGone &= !shadows.Contains(ShadowKey(setHandles[0][i])); }
	Check(siblingsGone, "all three textures of the destroyed set lose their shadow");
	Check(shadows.Contains(ShadowKey(setHandles[1][0])), "the other set keeps its shadows");
	std::vector<uint64_t> unknown = sets.Remove(0x777);
	Check(unknown.size() == 1 && unknown[0] == 0x777, "an unrecorded handle evicts just itself");
	// handle value reuse: a new set that reuses a recorded handle retires the old set
	uint64_t reusing[3] = { setHandles[1][0], 0xAAAA0001ull, 0xAAAA0002ull };
	std::vector<uint64_t> dropped = sets.Add(200, reusing);
	Check(dropped.size() == 3, "a reused handle retires the old set's three handles");
	for(int i = 0; i < 70; i++){
		uint64_t h[3] = { 0xB0000000ull + i * 3, 0xB0000001ull + i * 3, 0xB0000002ull + i * 3 };
		sets.Add(300, h);
	}
	Check(sets.Size() <= SwapSetRegistry::maxSets, "the swap set registry stays bounded");
	// DestroyAllSwapTextureSets(pid): only that process's sets are dropped
	SwapSetRegistry pids;
	const uint64_t appA[3] = { 0xA1, 0xA2, 0xA3 }, appA2[3] = { 0xA4, 0xA5, 0xA6 }, appB[3] = { 0xB1, 0xB2, 0xB3 };
	pids.Add(11, appA);
	pids.Add(22, appB);
	pids.Add(11, appA2);
	std::vector<uint64_t> gone = pids.RemoveProcess(11);
	Check(gone.size() == 6, "destroy all for a pid names every handle of that pid's sets");
	bool onlyA = true;
	for(uint64_t h : gone){ onlyA &= (h >= 0xA1 && h <= 0xA6); }
	Check(onlyA, "destroy all for a pid names only that pid's handles");
	Check(pids.Size() == 1, "the other process's set stays registered");
	std::vector<uint64_t> other = pids.Remove(0xB2);
	Check(other.size() == 3 && other[0] == 0xB1, "the surviving process's set is still intact for a later destroy");
	Check(pids.RemoveProcess(11).empty(), "a second destroy all for the same pid drops nothing");
	Check(sets.Size() > 0, "the bounded registry still holds sets after the churn");}

void TestReasonLog(){
	ReasonLog log;
	Check(log.Allow(RejectReason::PoseMismatch, 100.0), "first line for a reason is logged");
	Check(!log.Allow(RejectReason::PoseMismatch, 101.0), "the same reason is rate limited");
	Check(log.Allow(RejectReason::BoundsNotPartial, 101.0), "another reason is independent");
	Check(log.Allow(RejectReason::PoseMismatch, 111.0), "the reason is logged again after the interval");
	Check(std::string(ReasonText(RejectReason::ShaderWithoutViewMap)).find("stale") != std::string::npos, "the stale shader reason names its cause");
	Check(std::string(ReasonText(RejectReason::SharedInsetTexture)).find("shared by both eyes") != std::string::npos, "the shared inset texture reason names its cause");
	Check(log.Allow(RejectReason::SharedInsetTexture, 200.0), "the shared inset texture reason is rate limited like the others");
	Check(!log.Allow(RejectReason::SharedInsetTexture, 201.0), "... and not logged on every frame");
}
}

int main(){
	TestSingleLayer();
	TestFullPlusFovea();
	TestFullPlusDashboard();
	TestFullFoveaDashboard();
	TestMovingBounds();
	TestRegions();
	TestShadowKeys();
	TestSwapRotation();
	TestBoundedAndEvicted();
	TestReasonLog();
	std::cout << "LayerRouting: " << checks << " checks, " << failures << " failures\n";
	return failures ? 1 : 0;
}
