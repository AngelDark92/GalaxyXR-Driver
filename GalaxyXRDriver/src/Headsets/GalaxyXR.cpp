#include "../Config/SteamVRSettingsJournal.h"
#include "GalaxyXR.h"
#include <algorithm>
#include <vector>
#include <chrono>
#include "../Config/ConfigLoader.h"
#include "../Config/FrameConfigSnapshot.h"
#include "../Config/SdrColorPolicy.h"
#include "../Config/GameLinkLayoutPolicy.h"
#include "../Config/StreamTiers.h"
#include "../Config/VrlinkSettingsRouting.h"
#include "../Driver/GalaxyLinkEpoch.h"
#include "../Driver/Hooking/VrlinkSettingsHook.h"
#include "GalaxyXRStatusIcons.h"
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <utility>
#include <cstring>
#include "nlohmann/json.hpp"

// Read actual tuning from driver_vrlink; per-model copies are not read by the
// recognized Quest/PICO paths in the inspected VRLink build (2026-09-23).
static const char* VrlinkSection() {
    return gxr::VrlinkTuningSection(driverConfig.galaxyXr.vrlinkHeadsetProfile);
}
static void RestoreInactiveVrlinkSettings(const std::string& originalModel) {
    const auto& g = driverConfig.galaxyXr;
    const auto join = [](const std::vector<std::string>& sections) {
        std::string result;
        for(const auto& section : sections) { if(!result.empty()) result += ", "; result += section; }
        return result;
    };
    const std::string tuning = join(gxr::VrlinkTuningSections(g.vrlinkHeadsetProfile));
    const std::string capabilities = join(gxr::VrlinkCapabilitySections(g.vrlinkHeadsetProfile, originalModel));
    const bool useGalaxyProfile = g.vrlinkHeadsetProfile;
    gxrsettings::RestoreOwnedMatching([&](const std::string& section, const std::string& key) {
        return gxr::ShouldRestoreInactiveVrlinkKey(section, key, useGalaxyProfile, originalModel);
    });
    DriverLog("GalaxyXR: SteamVR destinations: tuning=[%s], baseline/capabilities=[%s], saved profile=%d; restart SteamVR to renegotiate",
        tuning.c_str(), capabilities.c_str(), (int)g.vrlinkHeadsetProfile);
}

// helper: set a string property only when it differs, returns true if written
static bool SetStringIfDifferent(vr::PropertyContainerHandle_t container, vr::ETrackedDeviceProperty prop, const std::string &value){
	std::string current = vr::VRProperties()->GetStringProperty(container, prop);
	if(current == value){
		return false;
	}
	vr::VRProperties()->SetStringProperty(container, prop, value.c_str());
	return true;
}

// prefix is one of headset_galaxy_xr_status / left_galaxy_xr_status /
// right_galaxy_xr_status (icon set by Vilkka, see icons/galaxy_xr/CREDITS.txt)
// returns true if any icon property was (re)written. the "ready" path is
// also the drift sentinel RunFrame polls: vrlink picks controller status
// icons from the HMD family and can rewrite them after we did (field
// 2026-08-25: with a samsung-default hmd_config the controller icons did
// not stick while models and bindings did), and that rewrite does not
// always reach us as a PropertyChanged event.
static bool SetDeviceIcons(vr::PropertyContainerHandle_t container, const std::string &prefix){
    if(prefix == "headset_galaxy_xr_status"){
        bool wrote = false;
        const std::string root = "{" + driverConfigLoader.info.driverName + "}/icons/galaxy_xr/";
        for(const auto& icon : gxr::kHeadsetStatusIcons)
            wrote |= SetStringIfDifferent(container, icon.property, root + icon.file);
        return wrote;
    }
	std::string base = "{" + driverConfigLoader.info.driverName + "}/icons/galaxy_xr/" + prefix;
	bool wrote = false;
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceOff_String,            base + "_off.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceSearching_String,      base + "_searching.gif");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceSearchingAlert_String, base + "_searching_alert.gif");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceReady_String,          base + "_ready.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceReadyAlert_String,     base + "_ready_alert.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceNotReady_String,       base + "_error.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceStandby_String,        base + "_standby.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceStandbyAlert_String,   base + "_standby_alert.png");
	wrote |= SetStringIfDifferent(container, vr::Prop_NamedIconPathDeviceAlertLow_String,       base + "_ready_low.png");
	return wrote;
}
static std::string ExpectedReadyIcon(const std::string &prefix){
	return "{" + driverConfigLoader.info.driverName + "}/icons/galaxy_xr/" +
        (prefix == "headset_galaxy_xr_status" ? "headset_galaxy_xr_ready.png" : prefix + "_ready.png");
}

// Physical panel geometry for the headset capability profile. The render
// override below uses the user's independently configurable dimensions.
static const int kGalaxyXrRenderWidth = 3552;
static const int kGalaxyXrRenderHeight = 3840;

// Write the requested render/transport widths and bandwidth unchanged, with
// vrlink's automatic pickers off. These are requests, not hardware capabilities.
struct VrlinkPathProbe {
	bool done = false;
	double lastAttempt = 0;
};
static VrlinkPathProbe pathProbe;

static void WriteStreamKeys(const char* section, int width, int bandwidth, int streamFormatWidth){
	gxrsettings::SetInt32(section, "encodeWidth", width);
	gxrsettings::SetInt32(section, "streamFormatWidth", streamFormatWidth);
	gxrsettings::SetBool(section, "automaticStreamFormatWidth", false);
	gxrsettings::SetBool(section, "automaticBandwidth", false);
	gxrsettings::SetInt32(section, "recommendedBandwidthMbit", bandwidth);
	gxrsettings::SetInt32(section, "targetBandwidth", bandwidth);
}

// 2026-10-16: Resolve the requested values without normalizing user input.
// 2026-11-17: Max Bitrate (galaxyXr.customBandwidthMbit) is the only bandwidth
// source; the retired streamFrame.nvencBandwidthOverrideMbit is folded into it
// by the nvencSettingsVersion 5 migration in ConfigLoader.
// Invalid or unsupported requests must be surfaced by validation/the encoder,
// rather than becoming a different request here or in the SteamVR journal.
// 2026-10-27: an unrecognized streamQuality has no tier to resolve. The driver
// applies the native defaults (custom tile and bandwidth) and the Companion
// shows a one-shot toast with the same values. Log once per process so the
// fallback is never silent. These defaults are the same Config.h values the
// GUI generator publishes, not separate literals.
static const GalaxyXrConfig &StreamQualityDefaults(){
	static const GalaxyXrConfig defaults{};
	return defaults;
}
static void LogUnknownStreamQualityOnce(const std::string &name){
	static std::atomic<bool> logged{false};
	if(logged.exchange(true)){ return; }
	DriverLog("GalaxyXR: stream quality '%s' is not recognized; using the fallback tile %d and %d Mbit/s encoder budget. Edit Tile Width or Max Bitrate in the Companion to replace them.",
		name.c_str(), StreamQualityDefaults().customStreamFormatWidth, StreamQualityDefaults().customBandwidthMbit);
}

int GalaxyXR_EffectiveTileWidth(){
	const auto &g = driverConfig.galaxyXr;
	const GxrStreamTier* tier = FindGxrStreamTier(g.streamQuality);
	const bool custom = g.streamQuality == "custom";
	if(!custom && !tier){ LogUnknownStreamQualityOnce(g.streamQuality); }
	const int requested = custom ? g.customStreamFormatWidth
		: (tier ? tier->width : StreamQualityDefaults().customStreamFormatWidth);
	static std::atomic<int> lastLoggedTile{-1};
	// One line whenever the requested tile differs from the last logged
	// one; no per-call spam
	if(lastLoggedTile.exchange(requested) != requested){
		DriverLog("GalaxyXR: requested tile (streamFormatWidth) = %d (not a confirmed hardware capability)", requested);
	}
	return requested;
}
int GalaxyXR_EffectiveBandwidthMbit(){
	const auto &g = driverConfig.galaxyXr;
	const GxrStreamTier* tier = FindGxrStreamTier(g.streamQuality);
	const bool custom = g.streamQuality == "custom";
	if(!custom && !tier){ LogUnknownStreamQualityOnce(g.streamQuality); }
	return custom ? g.customBandwidthMbit
		: (tier ? tier->bandwidthMbit : StreamQualityDefaults().customBandwidthMbit);
}

static void ApplyStreamQualitySettingIn(const char* section){
	pathProbe.done = false;
	const auto &g = driverConfig.galaxyXr;
	const GxrStreamTier* tier = FindGxrStreamTier(g.streamQuality);
	if(g.streamQuality == "custom" || tier){
		int encodeW = g.customEncodeWidth;
		int tile = GalaxyXR_EffectiveTileWidth();
		int bw = GalaxyXR_EffectiveBandwidthMbit();
		WriteStreamKeys(section, encodeW, bw, tile);
		DriverLog("GalaxyXR: stream quality '%s'%s: tile (streamFormatWidth) %d, %d Mbit/s (Max Bitrate), encodeWidth %d (inert); encoder settings are global (see NvencTap); effective next start/connect",
			tier ? tier->name : "custom", (tier && tier->name != g.streamQuality) ? " (mapped from legacy name)" : "", tile, bw, encodeW);
	}else{
		// Restore only unchanged journal-owned requests. Arbitrary user tuning
		// cannot be recognized safely using a list of historical default values.
		gxrsettings::RestoreOwnedKey(section, "encodeWidth");
		gxrsettings::RestoreOwnedKey(section, "streamFormatWidth");
		gxrsettings::RestoreOwnedKey(section, "recommendedBandwidthMbit");
		gxrsettings::RestoreOwnedKey(section, "targetBandwidth");
		vr::EVRSettingsError err = vr::VRSettingsError_None;
		bool a = vr::VRSettings()->GetBool(section, "automaticStreamFormatWidth", &err);
		if(err == vr::VRSettingsError_None && !a){
			gxrsettings::RestoreOwnedKey(section, "automaticStreamFormatWidth");
		}
		err = vr::VRSettingsError_None;
		a = vr::VRSettings()->GetBool(section, "automaticBandwidth", &err);
		if(err == vr::VRSettingsError_None && !a){
			gxrsettings::RestoreOwnedKey(section, "automaticBandwidth");
		}
	}
}

// 2026-09-23: prepare all supported APK identities before connection.
static void ApplyStreamQualitySetting(){
    for(const auto& section : gxr::VrlinkTuningSections(driverConfig.galaxyXr.vrlinkHeadsetProfile))
        ApplyStreamQualitySettingIn(section.c_str());
}

// ---------------------------------------------------------------------------
// vrlink runtime path recon. vrlink publishes (not reads) a handful of values
// under /driver_vrlink/ that the SteamVR settings UI binds to:
//   min_stream_format_width / max_stream_format_width  (bounds of the
//       "foveated stream format width" slider, step 64) - this is the
//       "1536 foveated transport maximum" the community observed; it is a
//       cap the driver reports, not a settings key anyone writes
//   foveation_enabled / effective_foveated_resolution
//   network_tested_bandwidth (detent on the bandwidth slider)
// values exist only once the headset is connected, so this polls until they
// resolve and logs them once. compare max_stream_format_width against the
// streamFormatWidth we wrote to see whether the request is being clamped.
// ---------------------------------------------------------------------------
// Optional resolution diagnostics share the versioned ABI/root used by the
// capability publisher. The previous _001/root=1 probe was never validated.
#ifdef GXR_VRPATHS_PROBE
template<typename T>
static bool ReadPathAs(gxrpaths::IVRPaths* paths, gxrpaths::PathHandle_t h, vr::PropertyTypeTag_t tag, T &v){
	gxrpaths::PathRead_t r{}; r.ulPath = h; r.unTag = tag; r.pvBuffer = &v; r.unBufferSize = sizeof(v);
	return paths->ReadPathBatch(gxrpaths::kRoot, &r, 1) == vr::TrackedProp_Success && r.eError == vr::TrackedProp_Success;
}

static bool ReadVrlinkPath(gxrpaths::IVRPaths* paths, const char* path, std::string &out){
	gxrpaths::PathHandle_t h = 0;
	std::string mutablePath = path;
	if(paths->StringToHandle(&h, &mutablePath[0]) != vr::TrackedProp_Success){ return false; }
	char buf[64];
	{ int32_t v = 0; if(ReadPathAs(paths, h, vr::k_unInt32PropertyTag, v)){ out = std::to_string(v); return true; } }
	{ double v = 0; if(ReadPathAs(paths, h, vr::k_unDoublePropertyTag, v)){ snprintf(buf, sizeof(buf), "%g", v); out = buf; return true; } }
	{ float v = 0; if(ReadPathAs(paths, h, vr::k_unFloatPropertyTag, v)){ snprintf(buf, sizeof(buf), "%g", v); out = buf; return true; } }
	{ bool v = false; if(ReadPathAs(paths, h, vr::k_unBoolPropertyTag, v)){ out = v ? "true" : "false"; return true; } }
	{ char v[128] = {}; if(ReadPathAs(paths, h, vr::k_unStringPropertyTag, v)){ out = v; return true; } }
	return false;
}

// call every frame; self-throttled. resets when stream settings change so a
// reconnect re-logs the (possibly new) cap.
static void ProbeVrlinkPaths(){
	if(pathProbe.done){ return; }
	double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	if(now - pathProbe.lastAttempt < 3.0){ return; }
	pathProbe.lastAttempt = now;
	vr::EVRInitError ie = vr::VRInitError_None;
	auto* paths = (gxrpaths::IVRPaths*)vr::VRDriverContext()->GetGenericInterface(gxrpaths::IVRPaths_Version, &ie);
	if(!paths || ie != vr::VRInitError_None){ return; }
	static const char* kPaths[] = {
		"/driver_vrlink/min_stream_format_width", "/driver_vrlink/max_stream_format_width",
		"/driver_vrlink/foveation_enabled", "/driver_vrlink/effective_foveated_resolution",
		"/driver_vrlink/network_tested_bandwidth", "/driver_vrlink/client_version",
	};
	std::string line; int got = 0;
	for(const char* pth : kPaths){
		std::string v;
		if(ReadVrlinkPath(paths, pth, v)){ ++got; line += std::string(pth + 15) + "=" + v + " "; }
	}
	if(line.find("max_stream_format_width=") == std::string::npos){ return; }
	vr::EVRSettingsError se = vr::VRSettingsError_None;
	int32_t sfw = vr::VRSettings()->GetInt32(VrlinkSection(), "streamFormatWidth", &se);
	DriverLog("GalaxyXR: vrlink runtime paths (%d/6): %s| our streamFormatWidth=%d", got, line.c_str(),
		se == vr::VRSettingsError_None ? sfw : -1);
	pathProbe.done = true;
}
#else
static void ProbeVrlinkPaths(){}
#endif

// ---------------------------------------------------------------------------
// vrlink per-headset profile section ("vrlink_<modelNumber>"), see
// GalaxyXrConfig::vrlinkHeadsetProfile. only writes on difference; on
// removal only removes keys still holding our values.
// ---------------------------------------------------------------------------
// These return true when the destination already holds the value or the write
// succeeded, false when the journaled write failed. Callers must not claim a
// write happened unless every call they depend on returned true.
static bool ReportSettingWrite(const char* section, const char* key, vr::EVRSettingsError err){
	if(err == vr::VRSettingsError_None){ return true; }
	DriverLog("GalaxyXR: FAILED to write SteamVR setting %s.%s (error %d); the request was not applied", section, key, (int)err);
	return false;
}
static bool SetInt32IfDifferent(const char* section, const char* key, int32_t v){
	vr::EVRSettingsError err = vr::VRSettingsError_None;
	int32_t cur = vr::VRSettings()->GetInt32(section, key, &err);
	if(err == vr::VRSettingsError_None && cur == v){ return true; }
	vr::EVRSettingsError writeError = vr::VRSettingsError_None;
	gxrsettings::SetInt32(section, key, v, &writeError);
	return ReportSettingWrite(section, key, writeError);
}
static bool SetBoolIfDifferent(const char* section, const char* key, bool v){
	vr::EVRSettingsError err = vr::VRSettingsError_None;
	bool cur = vr::VRSettings()->GetBool(section, key, &err);
	if(err == vr::VRSettingsError_None && cur == v){ return true; }
	vr::EVRSettingsError writeError = vr::VRSettingsError_None;
	gxrsettings::SetBool(section, key, v, &writeError);
	return ReportSettingWrite(section, key, writeError);
}
static bool SetStringSettingIfDifferent(const char* section, const char* key, const char* v){
	vr::EVRSettingsError err = vr::VRSettingsError_None;
	char current[512] = {0};
	vr::VRSettings()->GetString(section, key, current, sizeof(current), &err);
	if(err == vr::VRSettingsError_None && current[0] != '\0' && std::string(current) == v){ return true; }
	vr::EVRSettingsError writeError = vr::VRSettingsError_None;
	gxrsettings::SetString(section, key, v, &writeError);
	return ReportSettingWrite(section, key, writeError);
}
// 2026-10-21: vrlink only honours an unknown-model custom profile when the section carries
// "enable" true, and the SAME branch is the one that creates the /eyetracking component from
// "supportsEyeTracking". The client always reports this identity, so the section copies it
// verbatim; without the identity strings the enabled branch blanks the HMD name/tracking system.
static bool ApplyGalaxyProfileSectionIdentity(const char* section){
	bool ok = SetBoolIfDifferent(section, "enable", true);
	const std::pair<const char*, const char*> identity[] = {
		{"manufacturerName", "Samsung"},
		{"modelNumber", "xrvst2ue"},
		{"trackingSystemName", "SamsungVST"},
		{"controllerType", "galaxy_xr_hmd"},
		{"resourceRoot", "vrlink"},
		{"inputProfilePath", "{vrlink}/input/galaxy_xr_hmd_profile.json"},
		// 2026-10-21: vrlink's unknown-HMD settings branch activates the headset from
		// THIS section ("Found settings for unknown hmd. Attempting to retrieve serial
		// number for activation."), so an absent serialNumber made AddTrackedDevice run
		// with an empty serial: SteamVR dropped the HMD and the client timed out. The
		// value is the serial the client reports in ReceivedHMDStaticProps.
		{"serialNumber", "VRLINKHMDGALAXYXR"},
	};
	for(const auto& entry : identity){
		ok &= SetStringSettingIfDifferent(section, entry.first, entry.second);
	}
	return ok;
}
static void RemoveBoolIfOurs(const char* section, const char* key, bool ours){
	vr::EVRSettingsError err = vr::VRSettingsError_None;
	bool cur = vr::VRSettings()->GetBool(section, key, &err);
	if(err == vr::VRSettingsError_None && cur == ours){ gxrsettings::RestoreOwnedKey(section, key); }
}
// 2026-09-19 SDR10 baseline: resolve the effective profile request from
// ONE consistent settings snapshot under driverConfigLock. the rest of this
// file follows the existing convention of unlocked single-field config
// reads, but the resolver spans three config blocks (galaxyXr + customShader
// + streamFrame), so it takes the lock to rule out a torn hot-reload. the
// provider frame loop ALREADY holds this mutex around the shim RunFrame
// calls (see GalaxyXRDeviceProvider::RunFrame), so that path resolves
// directly instead - a lock_guard here would deadlock on the non-recursive
// mutex.
static gxr::Sdr10BaselinePolicy ResolveSdr10PolicyLocked(){
	std::lock_guard<std::mutex> g(driverConfigLock);
	return gxr::ResolveSdr10Policy(driverConfig);
}

static void ApplyHeadsetProfileSetting(const std::string &modelNumberIn, const gxr::Sdr10BaselinePolicy &policy){
	const auto &g = driverConfig.galaxyXr;
	// 2026-10-16: This profile publishes a fixed requested tile, not a probed
	// device limit. Keep both ends equal to the explicit request so neither
	// a historical 1024 minimum nor a codec default changes it at negotiation.
	int maxSfw = GalaxyXR_EffectiveTileWidth();
	// 2026-09-19 SDR10 baseline: the profile gate and the 10-bit request
	// follow the EFFECTIVE policy (active baseline forces both on, inactive
	// disables the 10-bit request and keeps stored geometry). the debug overlay is not
	// baseline-owned and keeps its stored-config read
	// 2026-10-23: H.264 is 8-bit only. the GUI switch reads Off and disabled
	// while that codec is selected; suppress the request here as well so a
	// hand-edited or older stored On cannot disagree with the visible field.
	if(policy.codecBlocked){
		DriverLog("GalaxyXR: SDR10 baseline is stored On but H.264 is selected (streamFrame.nvencCodec=1). H.264 carries 8-bit only, so the baseline's supports10bit request is suppressed; the Companion switch reads Off and disabled until another codec is selected. A stored explicit advanced profileSupports10bit request remains user-owned.");
	}
	for(const auto& section : gxr::VrlinkCapabilitySections(g.vrlinkHeadsetProfile, modelNumberIn)){
		DriverLog("GalaxyXR: headset profile apply: section %s profile=%d requestedTile=%d (fixed requested range) supports10bit=%d codecBlocked=%d debugRegionColoring=%d",
			section.c_str(), (int)policy.profileEnabled, maxSfw, (int)policy.profileSupports10bit, (int)policy.codecBlocked, (int)g.vrlinkDebugOverlay);
		const char* sec = section.c_str();
		// The enabled custom profile is what unlocks vrlink's eye-tracking component; identity
		// strings must be present because that branch rewrites them from the section.
		bool sectionOk = ApplyGalaxyProfileSectionIdentity(sec);
		// 2026-09-25: write an explicit OFF even with profile geometry disabled.
		// Restoring/removing this key could expose an earlier true value. The
		// journal still keeps that original value for uninstall/recovery.
		sectionOk &= SetBoolIfDifferent(sec, "supports10bit", policy.profileSupports10bit);
		// 2026-10-21: vrlink creates its /eyetracking component only when the profile
		// section says the headset supports eye tracking (driver_vrlink.dll reads this
		// exact key; known Quest/PICO models got it from built-in capabilities). The
		// Galaxy XR client always streams fine-tracking gaze, so request it in both
		// switch states and let the journal restore the original value.
		sectionOk &= SetBoolIfDifferent(sec, "supportsEyeTracking", true);
		if(policy.profileEnabled){
			sectionOk &= SetInt32IfDifferent(sec, "recommendedRenderWidth", kGalaxyXrRenderWidth);
			sectionOk &= SetInt32IfDifferent(sec, "recommendedRenderHeight", kGalaxyXrRenderHeight);
			sectionOk &= SetInt32IfDifferent(sec, "minStreamFormatWidth", maxSfw);
			sectionOk &= SetInt32IfDifferent(sec, "maxStreamFormatWidth", maxSfw);
			sectionOk &= SetInt32IfDifferent(sec, "minNonFoveatedStreamFormatWidth", maxSfw);
			sectionOk &= SetInt32IfDifferent(sec, "maxNonFoveatedStreamFormatWidth", maxSfw);
			if(!sectionOk){
				DriverLog("GalaxyXR: vrlink headset profile request [%s] was NOT fully applied: at least one journaled SteamVR write failed (see the FAILED lines above). "
					"vrlink may use its generic/default profile until the failure is resolved.", sec);
				continue;
			}
			DriverLog("GalaxyXR: wrote vrlink headset profile request [%s] (render %dx%d, supports10bit %d, fixed streamFormatWidth %d). "
				"Known Quest/PICO models use built-in capabilities; profile writes do not prove consumption. Verify driver_vrlink.txt after reconnect.",
				sec, kGalaxyXrRenderWidth, kGalaxyXrRenderHeight, (int)policy.profileSupports10bit, maxSfw);
			if(policy.active){
				// 2026-09-19 SDR10 baseline: this request is FORCED relative to
				// the stored config and is only a request until vrlink confirms
				// it at connect - a hot-applied flip does not renegotiate a
				// running stream
				DriverLog("GalaxyXR: SDR10 baseline: capability + supports10bit requested in selected baseline section (stored profile=%d 10bit=%d); REQUESTED ONLY, vrlink confirms at connect. verify driver_vrlink.txt 'Using 10bit mode: 1' after the next SteamVR start",
					(int)g.vrlinkHeadsetProfile, (int)g.profileSupports10bit);
			}
		}else{
			gxrsettings::RestoreOwnedKey(sec, "recommendedRenderWidth");
			gxrsettings::RestoreOwnedKey(sec, "recommendedRenderHeight");
			gxrsettings::RestoreOwnedKey(sec, "minStreamFormatWidth");
			gxrsettings::RestoreOwnedKey(sec, "maxStreamFormatWidth");
			gxrsettings::RestoreOwnedKey(sec, "minNonFoveatedStreamFormatWidth");
			gxrsettings::RestoreOwnedKey(sec, "maxNonFoveatedStreamFormatWidth");
			if(!sectionOk){
				DriverLog("GalaxyXR: vrlink headset profile identity/capability keys [%s] were NOT fully applied: at least one journaled SteamVR write failed (see the FAILED lines above).", sec);
			}
		}
	}
	for(const auto& section : gxr::VrlinkTuningSections(g.vrlinkHeadsetProfile)){
		// force10bit is retired; supports10bit is the capability request.
		// Restore only values with journal proof, not another tool's setting.
		RemoveBoolIfOurs(section.c_str(), "force10bit", true);
		// 2026-09-25: OFF is an explicit request, not recovery of an older
		// enabled value. Keep originals journaled for uninstall; the caller
		// applies explicit expert values/removals after this normal request.
		const bool overlayOk = SetBoolIfDifferent(section.c_str(), "debugRegionColoring", g.vrlinkDebugOverlay);
		if(overlayOk){
			DriverLog("GalaxyXR: wrote selected-section debugRegionColoring = %d (effective at next connect)",
				(int)g.vrlinkDebugOverlay);
		}else{
			DriverLog("GalaxyXR: selected-section debugRegionColoring = %d was NOT applied: a journaled SteamVR write failed", (int)g.vrlinkDebugOverlay);
		}
		// 2026-11-30: showAdvancedGraphs belongs to SteamVR Settings > Steam Link
		// (driver_vrlink). A value in this per-headset section would beat it, so
		// release any value this driver journaled earlier. An explicit extra key
		// is the user's opt-in and is written by ApplyVrlinkExtraKeysIn.
		const auto& graphExtraKeys = g.vrlinkExtraKeys;
		const bool explicitAdvancedGraphs = std::any_of(graphExtraKeys.begin(), graphExtraKeys.end(),
			[](const auto& entry){ return std::get<0>(entry) == "showAdvancedGraphs"; });
		if(!explicitAdvancedGraphs){
			gxrsettings::RestoreOwnedKey(section.c_str(), "showAdvancedGraphs");
		}
		DriverLog("GalaxyXR: showAdvancedGraphs in [%s] is left to SteamVR (driver_vrlink)%s",
			section.c_str(), explicitAdvancedGraphs ? " except for the explicit extra key" : "");
	}
}

// 2026-09-03: vrlink reads steamvr.vrsettings during ITS OWN init, ~3 ms
// before our HMD shim's Activate runs (run 1: "Using defaults as unknown
// headset" 20:18:25.893, our profile write 25.896). so a connect always ran
// on the PREVIOUS session's stream/profile keys; run 1's first connect went
// 10-bit from a stale supports10bit=true. this is called from the device
// provider's Init, long before vrlink's HMD comes up, with vrlink's native
// model number as the section name. the Activate-time calls remain as the
// hot-reload path (they only write on difference).
// Selected profile/global destination for the experimental keys; see
// GalaxyXrConfig::vrlinkExtraKeys. logs every write; vrlink's log is the
// oracle for whether a key is read at all.
static void ApplyVrlinkExtraKeysIn(const char* section){
	const auto &g = driverConfig.galaxyXr;
	if(g.vrlinkMaxVideoQueueLatencyUs > 0){
		gxrsettings::SetInt32(section, "maxVideoQueueLatencyUs", g.vrlinkMaxVideoQueueLatencyUs);
		DriverLog("GalaxyXR: vrlink maxVideoQueueLatencyUs = %d", g.vrlinkMaxVideoQueueLatencyUs);
	}else{
		gxrsettings::RestoreOwnedKey(section, "maxVideoQueueLatencyUs");
	}
	if(g.vrlinkBackoffRecoveryCoefficient > 0.0){
		gxrsettings::SetFloat(section, "backoffRecoveryCoefficient", (float)g.vrlinkBackoffRecoveryCoefficient);
		DriverLog("GalaxyXR: vrlink backoffRecoveryCoefficient = %g", g.vrlinkBackoffRecoveryCoefficient);
	}else{
		gxrsettings::RestoreOwnedKey(section, "backoffRecoveryCoefficient");
	}
	for(const auto &e : driverConfig.galaxyXr.vrlinkExtraKeys){
		const std::string &name = std::get<0>(e); char kind = std::get<1>(e); double v = std::get<2>(e);
		if(name.empty()){ continue; }
		// Debug Mode policy (2026-10-01): saved expert keys must not
		// reopen the region tint while the master is OFF. showAdvancedGraphs is
		// not gated: an explicit entry is the user's opt-in.
		if(!driverConfig.debugMode && name == "debugRegionColoring"){
			continue;
		}
        if(gxr::IsVrlinkReservedKey(name)){
            DriverLog("GalaxyXR: ignoring reserved vrlink extra key %s; driver registration is managed separately", name.c_str());
            continue;
        }
        if(kind != 'x' && !gxr::IsVrlinkTuningKey(name)){
            // Never a silent editable no-op: say exactly where the value lives and
            // what can consume it. It is NOT written to the shared driver_vrlink.
            DriverLog("GalaxyXR: vrlink extra key %s is not a routed tuning key; it is stored only in %s and takes effect only if VRLink reads it from that model profile (or the admitted-epoch driver_vrlink read overlay), otherwise it is inert",
                name.c_str(), section);
        }
		vr::EVRSettingsError err = vr::VRSettingsError_None;
		switch(kind){
			case 'i': gxrsettings::SetInt32(section, name.c_str(), (int32_t)v); DriverLog("GalaxyXR: vrlink extra key %s = %d (int)", name.c_str(), (int)v); break;
			case 'f': gxrsettings::SetFloat(section, name.c_str(), (float)v); DriverLog("GalaxyXR: vrlink extra key %s = %g (float)", name.c_str(), v); break;
			case 'b': gxrsettings::SetBool(section, name.c_str(), v != 0.0); DriverLog("GalaxyXR: vrlink extra key %s = %s (bool)", name.c_str(), v != 0.0 ? "true" : "false"); break;
			case 'x': gxrsettings::RemoveKeyInSection(section, name.c_str(), &err); DriverLog("GalaxyXR: vrlink extra key %s removed (%d)", name.c_str(), (int)err); break;
			default: break;
		}
	}
	if(!driverConfig.debugMode){
		// Explicit OFF preserves journal originals for uninstall and
		// clears requests left by an earlier enabled expert override.
		SetBoolIfDifferent(section, "debugRegionColoring", false);
	}
}

static void ApplyVrlinkExtraKeys(){
    // Explicit expert entries (set values, not removals) are the only
    // non-routed keys the scoped driver_vrlink read overlay may answer. They
    // live ONLY in the canonical profile; whether VRLink consumes a given name
    // from there or through the admitted-epoch overlay is VRLink's contract,
    // so an unknown key stays an inert request rather than a global write.
    std::vector<std::string> overlayKeys;
    for(const auto& entry : driverConfig.galaxyXr.vrlinkExtraKeys){
        if(std::get<1>(entry) != 'x' && !std::get<0>(entry).empty() && !gxr::IsVrlinkReservedKey(std::get<0>(entry)))
            overlayKeys.push_back(std::get<0>(entry));
    }
    gxr::vrlinksettings::SetExpertKeys(overlayKeys);
    for(const auto& section : gxr::VrlinkTuningSections(driverConfig.galaxyXr.vrlinkHeadsetProfile))
        ApplyVrlinkExtraKeysIn(section.c_str());
}

static void ApplyNativeResolutionSetting();

void GalaxyXR_EarlyApplyVrlinkSettings(){
	DriverLog("GalaxyXR: early vrlink settings apply (provider Init, before vrlink reads steamvr.vrsettings)");
	RestoreInactiveVrlinkSettings("");
	ApplyNativeResolutionSetting();
	ApplyStreamQualitySetting();
	ApplyHeadsetProfileSetting("", ResolveSdr10PolicyLocked());
	ApplyVrlinkExtraKeys();
}

// Write or restore the selected vrlink render override per config. Safe to call
// repeatedly; only writes on difference. changes are read by the compositor
// at SteamVR start, so mid-session toggles take effect next launch.
static void ApplyNativeResolutionSetting(){
    // 2026-09-24: native render geometry must not reset a user's refresh rate.
    // Retire old implicit 90 Hz writes only while the journal still owns them.
    // Keep explicit expert overrides (including removals) across HMD activation.
    const auto& extraKeys = driverConfig.galaxyXr.vrlinkExtraKeys;
    const bool explicitDisplayFrequency = std::any_of(extraKeys.begin(), extraKeys.end(),
        [](const auto& entry){ return std::get<0>(entry) == "displayFrequency"; });
    if(!explicitDisplayFrequency){
        for(const auto& target : gxr::VrlinkTuningSections(true))
            gxrsettings::RestoreOwnedKey(target.c_str(), "displayFrequency");
    }
    gxrsettings::RestoreOwnedKey("steamvr", "preferredRefreshRate");

    for(const auto& target : gxr::VrlinkTuningSections(driverConfig.galaxyXr.vrlinkHeadsetProfile)){
        const char* section = target.c_str();
        if(driverConfig.galaxyXr.nativeResolution){
            SetInt32IfDifferent(section, "renderWidth", driverConfig.galaxyXr.renderWidth);
            SetInt32IfDifferent(section, "renderHeight", driverConfig.galaxyXr.renderHeight);
            SetInt32IfDifferent(section, "overrideRenderWidth", driverConfig.galaxyXr.renderWidth);
            SetInt32IfDifferent(section, "overrideRenderHeight", driverConfig.galaxyXr.renderHeight);
        }else{
            for(const char* key : {"renderWidth", "renderHeight", "overrideRenderWidth", "overrideRenderHeight"})
                gxrsettings::RestoreOwnedKey(section, key);
        }
    }
}

// ---------------- HMD: Steam Link ownership (admission evidence) ----------------

// Parent-driver evidence shared by the HMD and controller registrars:
// Prop_ParentDriver_Uint64 must be readable AND equal the valid "vrlink"
// driver handle. Returns false on any failure (never guesses).
static bool ParentIsVrlink(uint32_t deviceId, vr::ETrackedPropertyError* errorOut = nullptr){
	vr::ETrackedPropertyError propertyError = vr::TrackedProp_Success;
	const vr::PropertyContainerHandle_t container = vr::VRProperties()->TrackedDeviceToPropertyContainer(deviceId);
	const uint64_t owner = container == vr::k_ulInvalidPropertyContainer ? 0
		: vr::VRProperties()->GetUint64Property(container, vr::Prop_ParentDriver_Uint64, &propertyError);
	if(container == vr::k_ulInvalidPropertyContainer){ propertyError = vr::TrackedProp_InvalidContainer; }
	if(errorOut){ *errorOut = propertyError; }
	const vr::DriverHandle_t vrlink = vr::VRDriverManager()->GetDriverHandle("vrlink");
	return propertyError == vr::TrackedProp_Success && vrlink != vr::k_ulInvalidDriverHandle && owner == vrlink;
}

bool GalaxyLinkHmdOwnershipShim::PreTrackedDeviceActivate(uint32_t &unObjectId, vr::EVRInitError &){
	// bind the device index BEFORE the original Activate (and any capability
	// work); this does not admit anything
	gxr::galaxylink::BindHmd(unObjectId);
	return true;
}

void GalaxyLinkHmdOwnershipShim::PosTrackedDeviceActivate(uint32_t &unObjectId, vr::EVRInitError &returnValue){
	vr::ETrackedPropertyError propertyError = vr::TrackedProp_Success;
	const bool owned = returnValue == vr::VRInitError_None && ParentIsVrlink(unObjectId, &propertyError);
	// original (pre-stamp) model: this shim is innermost, so no Galaxy XR
	// stamp exists yet. It may reflect the vrlink profile, so it can only
	// CORROBORATE: a conflicting non-empty model denies, a match never admits
	// by itself (the handshake + module + parent evidence already did).
	const vr::PropertyContainerHandle_t container = vr::VRProperties()->TrackedDeviceToPropertyContainer(unObjectId);
	const std::string model = container == vr::k_ulInvalidPropertyContainer ? std::string()
		: vr::VRProperties()->GetStringProperty(container, vr::Prop_ModelNumber_String);
	const bool corroborated = model.empty() || model == gxr::galaxylink::kOriginalModel;
	gxr::galaxylink::ConfirmHmd(unObjectId, owned && corroborated);
	const bool admitted = gxr::galaxylink::IsAdmittedDevice(unObjectId);
	DriverLog("GalaxyLink: HMD device %u activate=%d vrlink-parent=%d (property error %d) model=\"%s\" corroborated=%d -> %s (epoch %llu)",
		unObjectId, (int)returnValue, (int)owned, (int)propertyError, model.c_str(), (int)corroborated,
		admitted ? "ADMITTED" : "denied, foreign pass-through", (unsigned long long)gxr::galaxylink::CurrentEpoch());
}

bool GalaxyLinkHmdOwnershipShim::PreTrackedDeviceDeactivate(){
	// synchronous close; only this shim's own epoch (a newer one is untouched)
	gxr::galaxylink::CloseIfLineage(galaxyLinkLineage);
	return true;
}

bool GalaxyLinkControllerOwnershipShim::Owned() const{
	return registeredLineage != 0 && gxr::galaxylink::IsOpenLineage(registeredLineage);
}

bool GalaxyLinkControllerOwnershipShim::TryRegister(){
	if(!deviceProvider || deviceId == vr::k_unTrackedDeviceIndexInvalid || !gxr::galaxylink::TargetOpen()){
		return false;
	}
	if(!ParentIsVrlink(deviceId)){
		return false;
	}
	registeredLineage = gxr::galaxylink::CurrentLineage();
	deviceProvider->RegisterOwnedDevice(deviceId, registeredLineage);
	DriverLog("GalaxyLink: controller device %u registered under Steam Link epoch %llu (parent driver vrlink)", deviceId, (unsigned long long)registeredLineage);
	return true;
}

bool GalaxyLinkControllerOwnershipShim::PreTrackedDeviceActivate(uint32_t &unObjectId, vr::EVRInitError &){
	// registered BEFORE the original Activate so the input components that
	// vrlink creates during Activate are already attributable
	deviceId = unObjectId;
	activated = true;
	TryRegister();
	return true;
}

void GalaxyLinkControllerOwnershipShim::PosTrackedDeviceActivate(uint32_t &, vr::EVRInitError &returnValue){
	if(returnValue != vr::VRInitError_None && deviceProvider && deviceId != vr::k_unTrackedDeviceIndexInvalid){
		deviceProvider->UnregisterOwnedDevice(deviceId);
		registeredLineage = 0;
		activated = false;
	}
}

bool GalaxyLinkControllerOwnershipShim::PreTrackedDeviceDeactivate(){
	if(deviceProvider && deviceId != vr::k_unTrackedDeviceIndexInvalid){
		deviceProvider->UnregisterOwnedDevice(deviceId);
	}
	registeredLineage = 0;
	activated = false;
	return true;
}

void GalaxyLinkControllerOwnershipShim::RunFrame(){
	// a controller that activated before the HMD opened its epoch is adopted
	// once the open epoch exists (same exact-vrlink-parent evidence)
	if(activated && !Owned() && gxr::galaxylink::TargetOpen()){
		TryRegister();
	}
}

// ---------------- HMD ----------------

bool GalaxyXRHmdShim::EpochAdmitted() const{
	return galaxyLinkLineage != 0 && gxr::galaxylink::IsAdmittedLineage(galaxyLinkLineage);
}

void GalaxyXRHmdShim::ReleaseOwnership(const char* reason){
	if(ownershipReleased){ return; }
	ownershipReleased = true;
	DriverLog("GalaxyXRHmdShim: releasing Steam Link ownership (%s)", reason);
	RestoreTrackingCapabilities();
	if(active && haveBackup && identityApplied){
		// only the properties this shim itself wrote
		vr::VRProperties()->SetStringProperty(container, vr::Prop_ModelNumber_String, origModelNumber.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_ManufacturerName_String, origManufacturer.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_InputProfilePath_String, origHmdInputProfile.c_str());
		identityApplied = false;
	}
	active = false;
	// this object may return with fresh evidence (same lineage): remember it
	rearmObjectId = lastObjectId;
}

// Identify the component by its implementation module, not the spoofable headset
// identity. Leave other headsets and their display components untouched.
#ifdef _WIN32
static bool IsComponentOwnedByModule(vr::IVRDisplayComponent* component, HMODULE module){
	if(!component || !module) return false;
	const auto methods = *reinterpret_cast<void***>(component);
	HMODULE owner = nullptr;
	return methods && GetModuleHandleExW(
		GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(methods[0]), &owner) && owner == module;
}

static bool IsVrlinkDisplayComponent(vr::IVRDisplayComponent* component){
	return IsComponentOwnedByModule(component, GetModuleHandleW(L"driver_vrlink.dll"));
}
#else
static bool IsVrlinkDisplayComponent(vr::IVRDisplayComponent*){ return false; }
#endif

void GalaxyXRHmdShim::PosTrackedDeviceGetComponent(const char *&pchComponentNameAndVersion, void *&returnComponent){
	if(!returnComponent || std::strcmp(pchComponentNameAndVersion, vr::IVRDisplayComponent_Version) != 0) return;
	// an unadmitted / closed epoch hands the original display component back
	if(!EpochAdmitted()) return;
	auto* original = static_cast<vr::IVRDisplayComponent*>(returnComponent);
	if(IsVrlinkDisplayComponent(original)){
		returnComponent = new ShimDisplayComponent(this, original);
	}else if(!displayComponentUnrecognizedLogged){
		displayComponentUnrecognizedLogged = true;
		DriverLog("GalaxyXR: IVRDisplayComponent is not implemented by driver_vrlink.dll; manual render resolution is not applied");
	}
}

void GalaxyXRHmdShim::PosDisplayComponentGetRecommendedRenderTargetSize(uint32_t *&pnWidth, uint32_t *&pnHeight){
	std::lock_guard<std::mutex> lock(driverConfigLock);
	const auto& config = driverConfig.galaxyXr;
	if(!active || !EpochAdmitted() || !config.nativeResolution || !pnWidth || !pnHeight) return;
	// 2026-10-15: VRLink clamps each recommended dimension to 4096 even
	// after accepting larger renderWidth/renderHeight settings. Override its
	// final OpenVR recommendation, before SteamVR applies supersampling.
	const uint32_t originalWidth = *pnWidth, originalHeight = *pnHeight;
	bool expertWidth = false, expertHeight = false;
	for(const auto& entry : config.vrlinkExtraKeys){
		const auto& key = std::get<0>(entry);
		expertWidth |= key == "renderWidth" || key == "overrideRenderWidth";
		expertHeight |= key == "renderHeight" || key == "overrideRenderHeight";
	}
	// Explicit expert values/removals keep ownership of their respective axis.
	if(!expertWidth) *pnWidth = static_cast<uint32_t>(config.renderWidth);
	if(!expertHeight) *pnHeight = static_cast<uint32_t>(config.renderHeight);
	if((originalWidth != *pnWidth || originalHeight != *pnHeight)
			&& (loggedRenderWidth != *pnWidth || loggedRenderHeight != *pnHeight)){
		loggedRenderWidth = *pnWidth;
		loggedRenderHeight = *pnHeight;
		DriverLog("GalaxyXR: OpenVR render recommendation %ux%u -> %ux%u per eye; SteamVR resolution scaling still applies",
			originalWidth, originalHeight, *pnWidth, *pnHeight);
	}
}

void GalaxyXRHmdShim::PosTrackedDeviceActivate(uint32_t &unObjectId, vr::EVRInitError &returnValue){
	// SteamVR's activation path: driverConfigLock is not held here.
	ActivateShim(unObjectId, returnValue, false);
}

void GalaxyXRHmdShim::ActivateShim(uint32_t &unObjectId, vr::EVRInitError &returnValue, bool configLockHeld){
	identityApplied = false;
	iconPollFrames = 0;
	ownershipReleased = false;
	if(returnValue != vr::VRInitError_None){
		return;
	}
	container = vr::VRProperties()->TrackedDeviceToPropertyContainer(unObjectId);

	// 2026-11-06 fail closed: only the Steam Link Galaxy XR whose ORIGINAL
	// handshake model is xrvst2ue may be touched, and only after the inner
	// ownership shim admitted this exact epoch (Activate success + vrlink
	// parent + model corroboration). There is no accept-all and no identity,
	// GPU, PID or cosmetic-toggle fallback; SteamVR's null-driver placeholder,
	// foreign headsets and other Steam Link models never reach this point
	// wrapped, and an unadmitted device is left completely untouched.
	if(!EpochAdmitted() || !gxr::galaxylink::IsAdmittedDevice(unObjectId)){
		DriverLog("GalaxyXRHmdShim: device %u is not an admitted Steam Link Galaxy XR (epoch %llu); no settings, identity or capability change",
			unObjectId, (unsigned long long)galaxyLinkLineage);
		active = false;
		return;
	}
	lastObjectId = unObjectId;
	rearmObjectId = vr::k_unTrackedDeviceIndexInvalid;
	std::string serial = vr::VRProperties()->GetStringProperty(container, vr::Prop_SerialNumber_String);
	std::string trackingSystem = vr::VRProperties()->GetStringProperty(container, vr::Prop_TrackingSystemName_String);
	origModelNumber = vr::VRProperties()->GetStringProperty(container, vr::Prop_ModelNumber_String);
	DriverLog("GalaxyXRHmdShim: observed serial \"%s\" / tracking system \"%s\" / model \"%s\"",
		serial.c_str(), trackingSystem.c_str(), origModelNumber.c_str());
	origManufacturer = vr::VRProperties()->GetStringProperty(container, vr::Prop_ManufacturerName_String);
	origHmdInputProfile = vr::VRProperties()->GetStringProperty(container, vr::Prop_InputProfilePath_String);
	haveBackup = true;
	active = true;
	DriverLog("GalaxyXRHmdShim: activating settings/identity shim (was model=\"%s\" manufacturer=\"%s\")",
		origModelNumber.c_str(), origManufacturer.c_str());
	ApplyIdentity();
	RestoreInactiveVrlinkSettings(origModelNumber);
	appliedProfileRoute = driverConfig.galaxyXr.vrlinkHeadsetProfile;
	ApplyNativeResolutionSetting();
	appliedNativeResolution = driverConfig.galaxyXr.nativeResolution;
	appliedRenderWidth = driverConfig.galaxyXr.renderWidth;
	appliedRenderHeight = driverConfig.galaxyXr.renderHeight;
	ApplyStreamQualitySetting();
	// 2026-09-19 SDR10 baseline: track the EFFECTIVE values (not the stored
	// ones) so a baseline toggle re-applies the profile request even when
	// the stored booleans do not change. On the RunFrame re-arm path the
	// provider already holds driverConfigLock, so resolve directly there
	// (same rule as the SDR10 resolve in GalaxyXRHmdShim::RunFrame).
	const gxr::Sdr10BaselinePolicy baselinePolicy = configLockHeld
		? gxr::ResolveSdr10Policy(driverConfig)
		: ResolveSdr10PolicyLocked();
	ApplyHeadsetProfileSetting(origModelNumber, baselinePolicy);
	// 2026-09-25: explicit overrides must win after activation reapplies the
	// normal profile/stream/geometry keys, just as they do during early init.
	ApplyVrlinkExtraKeys();
	appliedHeadsetProfile = baselinePolicy.profileEnabled;
	appliedProfile10bit = baselinePolicy.profileSupports10bit;
	appliedDebugOverlay = driverConfig.galaxyXr.vrlinkDebugOverlay;
	appliedDebugMode = driverConfig.debugMode;
	appliedStreamQuality = driverConfig.galaxyXr.streamQuality;
	appliedCustomEncodeWidth = driverConfig.galaxyXr.customEncodeWidth;
	appliedCustomStreamFormatWidth = driverConfig.galaxyXr.customStreamFormatWidth;
	appliedCustomBandwidthMbit = driverConfig.galaxyXr.customBandwidthMbit;
	appliedProfileMaxSfw = GalaxyXR_EffectiveTileWidth();
	appliedExtraKeys = driverConfig.galaxyXr.vrlinkExtraKeys;
	appliedMaxVqLat = driverConfig.galaxyXr.vrlinkMaxVideoQueueLatencyUs; appliedBackoffCoef = driverConfig.galaxyXr.vrlinkBackoffRecoveryCoefficient;
	{
		std::lock_guard<std::mutex> lock(trackingCapabilitiesMutex);
		capabilityDeviceId = unObjectId;
		capabilityActive = true;
		lastCapabilityPoll = -1.0;
	}
}

void GalaxyXRHmdShim::ApplyIdentity(){
	if(!active || !driverConfig.galaxyXr.nativeIdentity){
		return;
	}
	bool wrote = false;
	wrote |= SetStringIfDifferent(container, vr::Prop_ModelNumber_String, "Galaxy XR");
	wrote |= SetStringIfDifferent(container, vr::Prop_ManufacturerName_String, "Samsung");
	if(SetDeviceIcons(container, "headset_galaxy_xr_status")){
		DriverLog("GalaxyXRHmdShim: status icons applied");
	}
	if(driverConfig.galaxyXr.nativeInputProfile){
		// repair the HMD's dangling {vrlink}/input/galaxy_xr_hmd_profile.json
		// reference with our shipped official copy
		wrote |= SetStringIfDifferent(container, vr::Prop_InputProfilePath_String,
			"{" + driverConfigLoader.info.driverName + "}/input/galaxy_xr_hmd_profile.json");
	}
	if(wrote){
		identityApplied = true;
		DriverLog("GalaxyXRHmdShim: identity applied");
	}
}

bool GalaxyXRHmdShim::PreTrackedDeviceDeactivate(){
	// the object is going away: it can never be re-armed
	rearmObjectId = vr::k_unTrackedDeviceIndexInvalid;
	RestoreTrackingCapabilities();
	if(active && haveBackup && identityApplied){
		DriverLog("GalaxyXRHmdShim: restoring original identity on deactivate");
		vr::VRProperties()->SetStringProperty(container, vr::Prop_ModelNumber_String, origModelNumber.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_ManufacturerName_String, origManufacturer.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_InputProfilePath_String, origHmdInputProfile.c_str());
	}
	active = false;
	return true;
}

void GalaxyXRHmdShim::UpdateTrackingCapabilities(){
	std::lock_guard<std::mutex> lock(trackingCapabilitiesMutex);
	if(!capabilityActive && !trackingCapabilities.HasPendingRestore()){ return; }
	const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	if(lastCapabilityPoll >= 0.0 && now - lastCapabilityPoll < 1.0){ return; }
	lastCapabilityPoll = now;

	vr::EVRInitError error = vr::VRInitError_None;
	auto* paths = static_cast<gxrpaths::IVRPaths*>(vr::VRDriverContext()->GetGenericInterface(gxrpaths::IVRPaths_Version, &error));
	if(!paths || error != vr::VRInitError_None){
		if(!capabilityInterfaceWarning){
			DriverLog("GalaxyXR: tracking capability publication unavailable: %s error=%d", gxrpaths::IVRPaths_Version, (int)error);
			capabilityInterfaceWarning = true;
		}
		return;
	}
	capabilityInterfaceWarning = false;
	if(!capabilityActive){
		const unsigned failed = trackingCapabilities.Restore(*paths);
		if(failed != lastCapabilityErrors){
			DriverLog("GalaxyXR: pending tracking capability restore, failed mask=%u", failed);
		}
		lastCapabilityErrors = failed;
		return;
	}

	// These GLOBAL VRLink paths are published only for the admitted Steam Link
	// Galaxy XR epoch (handshake + exact vrlink module + vrlink parent) while
	// its pose is connected. The cosmetic nativeIdentity switch is NOT an
	// eligibility input: it never grants or withholds this authority.
	vr::ETrackedPropertyError propertyError = vr::TrackedProp_Success;
	const auto owner = vr::VRProperties()->GetUint64Property(container, vr::Prop_ParentDriver_Uint64, &propertyError);
	const auto vrlink = vr::VRDriverManager()->GetDriverHandle("vrlink");
	vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
	bool connected = false;
	if(capabilityDeviceId < vr::k_unMaxTrackedDeviceCount){
		vr::VRServerDriverHost()->GetRawTrackedDevicePoses(0.0f, poses, capabilityDeviceId + 1);
		connected = poses[capabilityDeviceId].bDeviceIsConnected;
	}
	const bool ownedByVrlink = propertyError == vr::TrackedProp_Success
		&& vrlink != vr::k_ulInvalidDriverHandle && owner == vrlink;
	const bool admitted = EpochAdmitted() && gxr::galaxylink::IsAdmittedDevice(capabilityDeviceId);
	const unsigned eligibility = (admitted ? 1u : 0u)
		| (connected ? 2u : 0u) | (ownedByVrlink ? 4u : 0u);
	if(eligibility != lastCapabilityEligibility){
		DriverLog("GalaxyXR: tracking capability eligibility=%u (admitted-epoch=1 connected=2 VRLink-owner=4), owner query error=%d", eligibility, (int)propertyError);
		lastCapabilityEligibility = eligibility;
	}
	const bool publish = eligibility == 7;
	if(!publish){
		const unsigned failed = trackingCapabilities.Restore(*paths);
		if(failed && failed != lastCapabilityErrors){
			DriverLog("GalaxyXR: tracking capability restore failed mask=%u (hand=1 eye/face=2)", failed);
		}
		lastCapabilityErrors = failed;
		return;
	}
	const auto result = trackingCapabilities.Publish(*paths);
	if(result.changed){
		DriverLog("GalaxyXR: VRLink tracking capabilities published/read back: changed=%u ready=%u (hand=1 eye/face=2); Steam Link sharing/OSC preferences preserved", result.changed, result.ready);
	}
	if(result.failed && result.failed != lastCapabilityErrors){
		DriverLog("GalaxyXR: tracking capability publication/read-back failed mask=%u (hand=1 eye/face=2); retrying", result.failed);
	}
	lastCapabilityErrors = result.failed;
}

void GalaxyXRHmdShim::RestoreTrackingCapabilities(){
	std::lock_guard<std::mutex> lock(trackingCapabilitiesMutex);
	// Serialize the lifecycle transition with frame-time publication. A failed
	// restore retains ownership and RunFrame retries even after deactivation.
	capabilityActive = false;
	capabilityDeviceId = vr::k_unTrackedDeviceIndexInvalid;
	lastCapabilityPoll = -1.0;
	vr::EVRInitError error = vr::VRInitError_None;
	auto* paths = static_cast<gxrpaths::IVRPaths*>(vr::VRDriverContext()->GetGenericInterface(gxrpaths::IVRPaths_Version, &error));
	if(paths && error == vr::VRInitError_None){
		const unsigned failed = trackingCapabilities.Restore(*paths);
		lastCapabilityErrors = failed;
		DriverLog("GalaxyXR: tracking capability overrides released, failed mask=%u", failed);
	}else{
		DriverLog("GalaxyXR: tracking capability restore unavailable: interface error=%d", (int)error);
	}
}

void GalaxyXRHmdShim::RunFrame(){
    // the epoch closed (disconnect, session change, deactivate, cleanup):
    // stop acting and restore only what this shim itself changed
    if(active && !EpochAdmitted()){ ReleaseOwnership("epoch no longer admitted"); }
    // the SAME HMD object was re-admitted with a fresh session + handshake
    // (galaxylink::RebindHmd): re-run activation. A different HMD object never
    // reaches here (new lineage, new shims).
    if(!active && ownershipReleased && rearmObjectId != vr::k_unTrackedDeviceIndexInvalid
            && EpochAdmitted() && gxr::galaxylink::IsAdmittedDevice(rearmObjectId)){
        uint32_t id = rearmObjectId;
        rearmObjectId = vr::k_unTrackedDeviceIndexInvalid;
        vr::EVRInitError rearmError = vr::VRInitError_None;
        DriverLog("GalaxyXRHmdShim: device %u re-admitted with fresh evidence; re-arming", id);
        // GalaxyXRDeviceProvider::RunFrame holds driverConfigLock around this call
        ActivateShim(id, rearmError, true);
    }
    UpdateTrackingCapabilities();
    // vrlink can replace icon properties without delivering PropertyChanged.
    if(active && ++iconPollFrames >= 90){
        iconPollFrames = 0;
        if(driverConfig.galaxyXr.nativeIdentity) ApplyIdentity();
    }
    const bool routeChanged = active && driverConfig.galaxyXr.vrlinkHeadsetProfile != appliedProfileRoute;
    bool reapplyExtraKeys = routeChanged;
    if(routeChanged){
        RestoreInactiveVrlinkSettings(origModelNumber);
        appliedProfileRoute = driverConfig.galaxyXr.vrlinkHeadsetProfile;
    }
	if(active){
		ProbeVrlinkPaths();
	}
	// Reload dimensions as well as the switch; SteamVR consumes them next launch.
	if(active && (routeChanged || driverConfig.galaxyXr.nativeResolution != appliedNativeResolution
			|| driverConfig.galaxyXr.renderWidth != appliedRenderWidth
			|| driverConfig.galaxyXr.renderHeight != appliedRenderHeight)){
		appliedNativeResolution = driverConfig.galaxyXr.nativeResolution;
		appliedRenderWidth = driverConfig.galaxyXr.renderWidth;
		appliedRenderHeight = driverConfig.galaxyXr.renderHeight;
		ApplyNativeResolutionSetting();
		reapplyExtraKeys = true;
	}
	{
		const auto &g = driverConfig.galaxyXr;
		// v3: the profile's max width tracks the tile, so a stream change
		// re-applies the profile too
		int tileNow = GalaxyXR_EffectiveTileWidth();
		// 2026-09-19 SDR10 baseline: compare and track the EFFECTIVE values
		// (a baseline toggle must re-apply even with the stored booleans
		// unchanged). resolve WITHOUT the lock helper: the provider frame
		// loop already holds driverConfigLock for this whole call (see
		// GalaxyXRDeviceProvider::RunFrame), so
		// ResolveSdr10PolicyLocked() would deadlock on the non-recursive
		// mutex
		const gxr::Sdr10BaselinePolicy policy = gxr::ResolveSdr10Policy(driverConfig);
		if(active && (routeChanged || policy.profileEnabled != appliedHeadsetProfile || tileNow != appliedProfileMaxSfw
				|| policy.profileSupports10bit != appliedProfile10bit
				|| driverConfig.debugMode != appliedDebugMode
				|| g.vrlinkDebugOverlay != appliedDebugOverlay)){
			appliedDebugOverlay = g.vrlinkDebugOverlay;
			// An expert overlay can have been ON even when the normal
			// overlay flag stayed false across the master transition.
			appliedDebugMode = driverConfig.debugMode;
			appliedHeadsetProfile = policy.profileEnabled;
			appliedProfileMaxSfw = tileNow;
			appliedProfile10bit = policy.profileSupports10bit;
			ApplyHeadsetProfileSetting(origModelNumber, policy);
			reapplyExtraKeys = true;
		}
		bool customChanged = g.streamQuality == "custom" && (g.customEncodeWidth != appliedCustomEncodeWidth
			|| g.customStreamFormatWidth != appliedCustomStreamFormatWidth || g.customBandwidthMbit != appliedCustomBandwidthMbit);
		if(active && (routeChanged || g.streamQuality != appliedStreamQuality || customChanged)){
			appliedStreamQuality = g.streamQuality;
			appliedCustomEncodeWidth = g.customEncodeWidth;
			appliedCustomStreamFormatWidth = g.customStreamFormatWidth;
			appliedCustomBandwidthMbit = g.customBandwidthMbit;
			ApplyStreamQualitySetting();
			reapplyExtraKeys = true;
		}
		if(active && (reapplyExtraKeys || g.vrlinkExtraKeys != appliedExtraKeys || g.vrlinkMaxVideoQueueLatencyUs != appliedMaxVqLat
				|| g.vrlinkBackoffRecoveryCoefficient != appliedBackoffCoef)){
			appliedExtraKeys = g.vrlinkExtraKeys; appliedMaxVqLat = g.vrlinkMaxVideoQueueLatencyUs; appliedBackoffCoef = g.vrlinkBackoffRecoveryCoefficient;
			ApplyVrlinkExtraKeys();
		}
	}
}

void GalaxyXRHmdShim::HandleEvent(const vr::VREvent_t &event){
	// vrlink re-asserts properties after activation; reapply when our
	// container changes. ApplyIdentity only writes on difference, so the
	// PropertyChanged events caused by our own writes converge immediately.
	if(active && event.eventType == vr::VREvent_PropertyChanged && event.data.property.container == container){
		ApplyIdentity();
	}
}

// ---------------- Controllers ----------------

GalaxyXRControllerShim::GalaxyXRControllerShim(const std::string &serial) : serial(serial){
	isLeft = serial.find("Left") != std::string::npos;
}

void GalaxyXRControllerShim::PosTrackedDeviceActivate(uint32_t &unObjectId, vr::EVRInitError &returnValue){
	if(returnValue != vr::VRInitError_None){
		return;
	}
	container = vr::VRProperties()->TrackedDeviceToPropertyContainer(unObjectId);
	lastObjectId = unObjectId;

	// 2026-11-06 fail closed: a stock Quest-style VRLINKQ2_Controller_* serial
	// proves nothing. The inner ownership shim must have registered this device
	// under the OPEN Steam Link epoch (exact driver_vrlink parent); otherwise
	// the controller is left completely untouched.
	if(galaxyLinkOwnership && !galaxyLinkOwnership->Owned()){
		DriverLog("GalaxyXRControllerShim: %s is not owned by an open Steam Link epoch; leaving identity/profile untouched", serial.c_str());
		active = false;
		pendingObjectId = unObjectId; // adopted from RunFrame if the epoch opens later
		return;
	}
	pendingObjectId = vr::k_unTrackedDeviceIndexInvalid;
	std::string trackingSystem = vr::VRProperties()->GetStringProperty(container, vr::Prop_TrackingSystemName_String);
	std::string origModel = vr::VRProperties()->GetStringProperty(container, vr::Prop_ModelNumber_String);
	DriverLog("GalaxyXRControllerShim: %s tracking system \"%s\" / model \"%s\"",
		serial.c_str(), trackingSystem.c_str(), origModel.c_str());
	origRenderModel = vr::VRProperties()->GetStringProperty(container, vr::Prop_RenderModelName_String);
	origInputProfile = vr::VRProperties()->GetStringProperty(container, vr::Prop_InputProfilePath_String);
	origControllerType = vr::VRProperties()->GetStringProperty(container, vr::Prop_ControllerType_String);
	haveBackup = true;
	active = true;
	DriverLog("GalaxyXRControllerShim: activating for %s (was rendermodel=\"%s\")", serial.c_str(), origRenderModel.c_str());
	ApplyIdentity();
}

// generate a uniformly scaled copy of a render model folder: OBJ vertex
// positions and the json's length-valued fields (component origins, motion
// pivot/center, press_translate) are multiplied; direction vectors (axis)
// and angles (rotate_xyz, value_mapping, joystick ranges) are copied as-is;
// all other files (mtl, textures) are copied verbatim.
// GalaxyXrConfig::simulateTouch: add or remove the oculus_touch layout in
// the shipped remapping json (in the driver's resource dir, so it survives
// rebuilds as long as the flag is set). SteamVR reads the file at startup.
static void SyncTouchLayout(){
	// 2026-09-05: the official profile's remapping shipped WITHOUT an
	// oculus_touch layout. OpenXR apps that suggest the Touch interaction
	// profile (Pools VR: "Created default binding ... Controller type
	// 'oculus_touch'") and OpenVR apps with Touch bindings then had no
	// route to galaxy_xr_controller: no controllers at all in Pools, and
	// thumbstick click / trigger touch lost through the knuckles
	// autoremapping fallback. galaxy_xr_controller declares exactly the
	// Touch component set, so the layout is the identity form
	// ("remappings": [], simulate_controller_type) the working Samsung
	// profile uses. it is now shipped in the json AND repaired here (older
	// resource dirs, or the autoremapping-style layout an earlier build
	// wrote). simulateTouch only controls the render-model / HMD
	// simulation flags on that layout.
	static bool synced = false;
	if(synced){ return; }
	synced = true;
	namespace fs = std::filesystem;
	try{
		std::string path = driverConfigLoader.info.driverResources + "/input/galaxy_xr_controller_remapping.json";
		if(!fs::exists(path)){ return; }
		nlohmann::json j;
		{
			std::ifstream in(path);
			in >> j;
		}
		if(!j.contains("layouts") || !j["layouts"].is_array()){ return; }
		nlohmann::json &layouts = j["layouts"];
		bool sim = driverConfig.galaxyXr.simulateTouch;
		nlohmann::json touch = {
			{"priority", 100}, // Touch (100) leads over knuckles (20): apps with Touch bindings keep their Touch route, like Samsung's own remapping
			{"from_controller_type", "oculus_touch"},
			{"simulate_controller_type", true},
			{"simulate_render_model", sim},
			{"simulate_HMD", sim},
			{"remappings", nlohmann::json::array()},
		};
		int touchIndex = -1, knucklesIndex = -1;
		for(int i = 0; i < (int)layouts.size(); i++){
			std::string from = layouts[i].value("from_controller_type", "");
			if(from == "oculus_touch"){ touchIndex = i; }
			if(from == "knuckles"){ knucklesIndex = i; }
		}
		bool changed = false;
		if(touchIndex < 0){
			// right after the knuckles layout (or first if there is none)
			layouts.insert(layouts.begin() + (knucklesIndex >= 0 ? knucklesIndex + 1 : 0), touch);
			changed = true;
		}else if(layouts[touchIndex] != touch){
			layouts[touchIndex] = touch;
			changed = true;
		}
		if(changed){
			std::ofstream out(path, std::ios::trunc);
			out << j.dump(2) << "\n";
			DriverLog("GalaxyXRControllerShim: remapping oculus_touch identity layout %s (simulateTouch=%d; effective next SteamVR start)",
				touchIndex < 0 ? "added" : "repaired", sim ? 1 : 0);
		}
	}catch(const std::exception &e){
		DriverLog("GalaxyXRControllerShim: remapping sync failed: %s", e.what());
	}
}

// hand_anchor values (see GalaxyXrConfig::handAnchor*) for one hand, in
// render model units (metres / degrees), mirrored for the right hand
struct HandAnchorLocal{
	double origin[3];
	double rotateXyz[3];
};
static HandAnchorLocal HandAnchorFor(bool isLeft){
	const GalaxyXrConfig &g = driverConfig.galaxyXr;
	double m = isLeft ? 1.0 : -1.0;
	HandAnchorLocal a;
	a.origin[0] = m * g.handAnchorXCm * 0.01;
	a.origin[1] = g.handAnchorYCm * 0.01;
	a.origin[2] = g.handAnchorZCm * 0.01;
	a.rotateXyz[0] = g.handAnchorPitchDeg;
	a.rotateXyz[1] = m * g.handAnchorYawDeg;
	a.rotateXyz[2] = m * g.handAnchorRollDeg;
	return a;
}
static bool HandAnchorIsIdentity(){
	const GalaxyXrConfig &g = driverConfig.galaxyXr;
	if(g.officialComponents){ return false; } // official set always needs a generated variant
	return g.handAnchorXCm == 0.0 && g.handAnchorYCm == 0.0 && g.handAnchorZCm == 0.0
		&& g.handAnchorPitchDeg == 0.0 && g.handAnchorYawDeg == 0.0 && g.handAnchorRollDeg == 0.0
		&& g.meshOffsetXCm == 0.0 && g.meshOffsetYCm == 0.0 && g.meshOffsetZCm == 0.0;
}
// mesh counter-translation for one hand, metres, X mirrored for the right
static void MeshOffsetFor(bool isLeft, double out[3]){
	const GalaxyXrConfig &g = driverConfig.galaxyXr;
	out[0] = (isLeft ? 1.0 : -1.0) * g.meshOffsetXCm * 0.01;
	out[1] = g.meshOffsetYCm * 0.01;
	out[2] = g.meshOffsetZCm * 0.01;
}
// Samsung's official pose components (left hand, metres / degrees), copied
// from Game Link's vst_controller_left.json. all pure-X rotations except
// base (yaw 180). right hand: X negated, yaw negated.
struct OfficialComponent{
	const char* name;
	double origin[3];
	double pitchDeg;
	double yawDeg;
};
static const OfficialComponent kOfficialComponents[] = {
	{"base",             {-0.0034,   -0.0034,     0.1491},    -0.4, 180.0},
	{"tip",              { 0.011811, -0.030531,   0.020703},  -37.4,  0.0},
	{"openxr_aim",       { 0.007,    -0.03894766, 0.00949694}, -39.4, 0.0},
	{"openxr_grip",      { 0.007,    -0.000242,   0.098076},   20.6,  0.0},
	{"openxr_handmodel", {-0.01125,  -0.00182941, 0.1019482}, -39.4,  0.0},
	{"handgrip",         { 0.002469,  0.003,      0.097},       5.037, 0.0},
	{"grip",             { 0.002469,  0.003,      0.097},       5.037, 0.0},
};
// must match DeviceProvider's gripConvention constants
static const double kGripConventionPitchDeg = 22.0;
static const double kGripConventionZ = 0.05;
// rebase an official component (authored against vrlink raw) into our raw
// frame: new = T^-1 * official, T = rotate X by 22deg then translate 5cm
// along local Z. for the pure-X components the pitch simply drops by 22;
// for base (yaw 180) the X rotation conjugates through the Y flip:
// R_x(-22) R_y(180) R_x(-0.4) = R_x(-21.6) R_y(180), written assuming
// rotate_xyz applies X before Y. if base shows up mirrored in pitch the
// euler order is the other way and the sign flips (base is cosmetic).
static void OfficialComponentFor(const OfficialComponent &c, bool isLeft, bool rebase, double outOrigin[3], double outRot[3]){
	double m = isLeft ? 1.0 : -1.0;
	double o[3] = {m * c.origin[0], c.origin[1], c.origin[2]};
	double pitch = c.pitchDeg;
	double yaw = m * c.yawDeg;
	if(rebase){
		double a = -kGripConventionPitchDeg * 3.14159265358979323846 / 180.0;
		double ca = cos(a), sa = sin(a);
		double d[3] = {o[0], o[1], o[2] - kGripConventionZ};
		o[0] = d[0];
		o[1] = ca * d[1] - sa * d[2];
		o[2] = sa * d[1] + ca * d[2];
		if(fabs(c.yawDeg) > 90.0){
			pitch = -kGripConventionPitchDeg - c.pitchDeg;
		}else{
			pitch = c.pitchDeg - kGripConventionPitchDeg;
		}
	}
	// fold the pose trims (applied to raw AFTER the convention): the
	// physical points must stay put when the hand pose is trimmed
	if(rebase && driverConfig.galaxyXr.componentRebaseIncludeTrim){
		const ControllersConfig &cc = driverConfig.controllers;
		double tPos[3] = {cc.positionOffsetCm[0], cc.positionOffsetCm[1], cc.positionOffsetCm[2]};
		double tYaw = cc.rotationOffsetDeg[1];
		if(!isLeft && cc.mirrorOffsetsForRightHand){ tPos[0] = -tPos[0]; tYaw = -tYaw; }
		const double* hp = isLeft ? cc.leftPositionOffsetCm : cc.rightPositionOffsetCm;
		const double* hr = isLeft ? cc.leftRotationOffsetDeg : cc.rightRotationOffsetDeg;
		for(int i = 0; i < 3; i++){ tPos[i] = (tPos[i] + hp[i]) * 0.01; }
		tYaw += hr[1];
		// trim = translate t (local) then rotate R_y(yaw): comp' = R_y(-yaw) (comp - t)
		double b = -tYaw * 3.14159265358979323846 / 180.0;
		double cb = cos(b), sb = sin(b);
		double d[3] = {o[0] - tPos[0], o[1] - tPos[1], o[2] - tPos[2]};
		o[0] = cb * d[0] + sb * d[2];
		o[1] = d[1];
		o[2] = -sb * d[0] + cb * d[2];
		yaw += -tYaw;
	}
	// aim-family measured correction
	if(std::string(c.name) == "tip" || std::string(c.name) == "openxr_aim"){
		o[0] += m * driverConfig.galaxyXr.aimTrimXCm * 0.01;
		o[1] += driverConfig.galaxyXr.aimTrimYCm * 0.01;
		o[2] += driverConfig.galaxyXr.aimTrimZCm * 0.01;
	}
	outOrigin[0] = o[0]; outOrigin[1] = o[1]; outOrigin[2] = o[2];
	outRot[0] = pitch; outRot[1] = yaw; outRot[2] = 0.0;
}

// short stable tag of the anchor values for the variant folder name, so a
// value change produces a NEW model name and SteamVR reloads it live
static std::string HandAnchorTag(){
	if(HandAnchorIsIdentity()){ return ""; }
	const GalaxyXrConfig &g = driverConfig.galaxyXr;
	char buf[512];
	const ControllersConfig &cc = driverConfig.controllers;
	snprintf(buf, sizeof(buf), "%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_m%.1f_%.1f_%.1f_o%d_gc%d_a%.1f_%.1f_%.1f_t%d_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f_%.1f",
		g.handAnchorXCm, g.handAnchorYCm, g.handAnchorZCm,
		g.handAnchorPitchDeg, g.handAnchorYawDeg, g.handAnchorRollDeg,
		g.meshOffsetXCm, g.meshOffsetYCm, g.meshOffsetZCm,
		g.officialComponents ? 1 : 0, g.gripConvention ? 1 : 0,
		g.aimTrimXCm, g.aimTrimYCm, g.aimTrimZCm,
		g.componentRebaseIncludeTrim ? 1 : 0,
		cc.positionOffsetCm[0], cc.positionOffsetCm[1], cc.positionOffsetCm[2], cc.rotationOffsetDeg[1],
		cc.leftPositionOffsetCm[0], cc.leftPositionOffsetCm[1], cc.leftPositionOffsetCm[2], cc.leftRotationOffsetDeg[1],
		cc.rightPositionOffsetCm[0], cc.rightPositionOffsetCm[1], cc.rightPositionOffsetCm[2], cc.rightRotationOffsetDeg[1],
		cc.mirrorOffsetsForRightHand ? 1.0 : 0.0);
	std::string h = buf;
	uint32_t x = 2166136261u;
	for(char c : h){ x = (x ^ (uint8_t)c) * 16777619u; }
	snprintf(buf, sizeof(buf), "_a%08x", x);
	return buf;
}

static bool GenerateScaledRenderModel(const std::string &srcDir, const std::string &dstDir, double scale, const std::string &srcJsonName, const std::string &dstJsonName, const HandAnchorLocal *anchor, const double *meshOffset, bool isLeft){
	namespace fs = std::filesystem;
	try{
		// regenerate when the source json is newer than the variant: the
		// pose-anchor components (handgrip/openxr_grip/grip) are edited in
		// the base asset, and a cached variant must not keep serving stale
		// anchors after a rebuild
		if(fs::exists(dstDir)){
			fs::path dstJson = fs::path(dstDir) / dstJsonName;
			fs::path srcJson = fs::path(srcDir) / srcJsonName;
			if(fs::exists(dstJson) && fs::exists(srcJson)
					&& fs::last_write_time(srcJson) <= fs::last_write_time(dstJson)){
				return true;
			}
			DriverLog("GalaxyXRControllerShim: scaled render model %s is older than its source - regenerating", dstDir.c_str());
			fs::remove_all(dstDir);
		}
		std::string tmpDir = dstDir + ".tmp";
		fs::remove_all(tmpDir);
		fs::create_directories(tmpDir);
		for(const auto &entry : fs::directory_iterator(srcDir)){
			if(!entry.is_regular_file()){ continue; }
			std::string name = entry.path().filename().string();
			std::string ext = entry.path().extension().string();
			if(ext == ".obj"){
				std::ifstream in(entry.path());
				std::ofstream out(fs::path(tmpDir) / name);
				std::string line;
				while(std::getline(in, line)){
					double x, y, z;
					if(line.rfind("v ", 0) == 0 && sscanf(line.c_str(), "v %lf %lf %lf", &x, &y, &z) == 3){
						char buf[128];
						snprintf(buf, sizeof(buf), "v %.6f %.6f %.6f", x * scale, y * scale, z * scale);
						out << buf << "\n";
					}else{
						out << line << "\n";
					}
				}
			}else if(name == srcJsonName){
				std::ifstream in(entry.path());
				nlohmann::json j = nlohmann::json::parse(in, nullptr, true, true);
				// pose-anchor components (handgrip, openxr_grip, tip, aim, base:
				// entries with no mesh "filename") describe physical points
				// measured against the tracking origin in real metres; they are
				// NOT scaled with the mesh. only mesh-bearing components carry
				// their origins/pivots along with the geometry.
				std::function<void(nlohmann::json&, bool)> walk = [&](nlohmann::json &node, bool poseAnchor){
					if(node.is_object()){
						for(auto &item : node.items()){
							const std::string &key = item.key();
							nlohmann::json &val = item.value();
							if(key == "components" && val.is_object()){
								for(auto &comp : val.items()){
									bool anchor = comp.value().is_object() && !comp.value().contains("filename");
									walk(comp.value(), anchor);
								}
								continue;
							}
							if(poseAnchor && key == "origin"){
								continue;
							}
							if(val.is_array() && (key == "origin" || key == "pivot" || key == "center" || key == "press_translate")){
								for(auto &n : val){
									if(n.is_number()){ n = n.get<double>() * scale; }
								}
							}else{
								walk(val, poseAnchor);
							}
						}
					}else if(node.is_array()){
						for(auto &child : node){ walk(child, poseAnchor); }
					}
				};
				walk(j, false);
				// mesh counter-translation: shift every mesh-bearing component's
				// origin (after scaling, real metres) so the visible shell moves
				// without touching any pose anchor
				if(meshOffset && (meshOffset[0] != 0 || meshOffset[1] != 0 || meshOffset[2] != 0)
						&& j.contains("components") && j["components"].is_object()){
					for(auto &comp : j["components"].items()){
						nlohmann::json &c = comp.value();
						if(!c.is_object() || !c.contains("filename")){ continue; }
						nlohmann::json &local = c["component_local"];
						if(!local.is_object()){ local = nlohmann::json::object(); }
						nlohmann::json &origin = local["origin"];
						if(!origin.is_array() || origin.size() != 3){ origin = {0.0, 0.0, 0.0}; }
						for(int i = 0; i < 3; i++){
							origin[i] = origin[i].get<double>() + meshOffset[i];
						}
					}
				}
				// official Samsung pose components, rebased into our raw frame
				// (see GalaxyXrConfig::officialComponents). never scaled.
				if(driverConfig.galaxyXr.officialComponents && j.contains("components") && j["components"].is_object()){
					for(const OfficialComponent &c : kOfficialComponents){
						double o[3], r[3];
						OfficialComponentFor(c, isLeft, driverConfig.galaxyXr.gripConvention, o, r);
						nlohmann::json &comp = j["components"][c.name];
						comp["component_local"]["origin"] = {o[0], o[1], o[2]};
						comp["component_local"]["rotate_xyz"] = {r[0], r[1], r[2]};
					}
					DriverLog("GalaxyXRControllerShim: official pose components written (%s, rebase=%d)",
						isLeft ? "left" : "right", driverConfig.galaxyXr.gripConvention ? 1 : 0);
				}
				// hand_anchor: written from config (never scaled - real metres)
				if(anchor && j.contains("components") && j["components"].is_object()){
					nlohmann::json &comp = j["components"]["hand_anchor"];
					comp["component_local"]["origin"] = {anchor->origin[0], anchor->origin[1], anchor->origin[2]};
					comp["component_local"]["rotate_xyz"] = {anchor->rotateXyz[0], anchor->rotateXyz[1], anchor->rotateXyz[2]};
				}
				std::ofstream out(fs::path(tmpDir) / dstJsonName);
				out << j.dump(1);
			}else{
				fs::copy_file(entry.path(), fs::path(tmpDir) / name);
			}
		}
		fs::rename(tmpDir, dstDir);
		return true;
	}catch(const std::exception &e){
		DriverLog("GalaxyXR: failed to generate scaled render model %s: %s", dstDir.c_str(), e.what());
		return false;
	}
}

// purge scaled variants other than the one currently wanted (~7MB each
// while the user dials the knob)
static void PurgeStaleScaledModels(const std::string &rendermodelsDir, const std::string &keepPrefix){
	namespace fs = std::filesystem;
	try{
		for(const auto &entry : fs::directory_iterator(rendermodelsDir)){
			std::string name = entry.path().filename().string();
			if(name.rfind("vst_controller_s", 0) == 0 && name.rfind(keepPrefix, 0) != 0){
				fs::remove_all(entry.path());
			}
		}
	}catch(const std::exception &){}
}

std::string GalaxyXRControllerShim::TargetModelName(){
	// replace the dangling {vrlink}/rendermodels/vst_controller_* reference
	// (never resolves: vrlink ships no such model) with our converted asset.
	// a non-empty renderModelVariant redirects to a tuning variant folder;
	// SteamVR reloads the model whenever the name changes, which is what
	// makes live alignment iteration possible.
	// official animated Steam Link models (see resources/PERMISSIONS.md)
	std::string base = "vst_controller";
	std::string variant = driverConfig.galaxyXr.renderModelVariant;
	if(!variant.empty()){
		// a stale variant key (e.g. a tuning session that ended without
		// 'done', followed by a rebuild that purged the tune folders) must
		// not leave the controllers without a model: only honor the variant
		// when its folder actually exists, otherwise fall back and log
		std::string variantDir = driverConfigLoader.info.driverResources + "/rendermodels/" + variant + "_" + (isLeft ? "left" : "right");
		if(std::filesystem::exists(variantDir)){
			base = variant;
		}else{
			DriverLog("GalaxyXRControllerShim: renderModelVariant \"%s\" has no folder at %s - using default model",
				variant.c_str(), variantDir.c_str());
		}
	}
	// uniform whole-model-system scale: generate (once per value) a variant
	// with geometry, component origins and motion pivots scaled together,
	// and swap to it via the name-change reload. tuning variants win.
	int scalePct = (int)std::lround(driverConfig.galaxyXr.renderModelScale * 100.0);
	if(scalePct < 50 || scalePct > 200){ scalePct = 100; }
	std::string anchorTag = HandAnchorTag();
	// a generated variant is needed for a non-unit scale OR a non-identity
	// hand_anchor; the folder name carries both so either change reloads
	if(variant.empty() && (scalePct != 100 || !anchorTag.empty())){
		std::string hand = isLeft ? "left" : "right";
		std::string scaledBase = "vst_controller_s" + std::to_string(scalePct) + anchorTag;
		std::string rmDir = driverConfigLoader.info.driverResources + "/rendermodels";
		static std::mutex genMutex;
		std::lock_guard<std::mutex> lock(genMutex);
		PurgeStaleScaledModels(rmDir, scaledBase);
		HandAnchorLocal anchor = HandAnchorFor(isLeft);
		double meshOffset[3];
		MeshOffsetFor(isLeft, meshOffset);
		bool ok = GenerateScaledRenderModel(
			rmDir + "/vst_controller_" + hand,
			rmDir + "/" + scaledBase + "_" + hand,
			scalePct / 100.0,
			"vst_controller_" + hand + ".json",
			scaledBase + "_" + hand + ".json",
			&anchor, meshOffset, isLeft);
		if(ok){
			base = scaledBase;
		}
	}
	return "{" + driverConfigLoader.info.driverName + "}/rendermodels/" + base + "_" + (isLeft ? "left" : "right");
}

void GalaxyXRControllerShim::ApplyIdentity(){
	// 2026-10-24: controllerBypass is the master controller disable. A shim
	// created before the switch went on must not reapply identity/profile
	// while it is on (a fresh session never creates the shim at all).
	if(!active || driverConfig.galaxyXr.controllerBypass){
		return;
	}
	// the shim now also exists for input-profile-only setups, so the
	// model/icon half is gated on nativeIdentity here rather than at creation
	if(driverConfig.galaxyXr.nativeIdentity){
		std::string model = TargetModelName();
		bool wrote = SetStringIfDifferent(container, vr::Prop_RenderModelName_String, model);
		if(SetDeviceIcons(container, isLeft ? "left_galaxy_xr_status" : "right_galaxy_xr_status")){
			DriverLog("GalaxyXRControllerShim: status icons applied for %s", serial.c_str());
		}
		if(wrote){
			appliedModel = model;
			DriverLog("GalaxyXRControllerShim: rendermodel %s applied for %s", model.c_str(), serial.c_str());
		}
	}
	if(gxr::GameLinkLayoutMode(driverConfig)){
		// Game Link layout: Samsung's own input profile and controller type, the
		// identity its PC driver gives the controllers. its remapping tells
		// Touch-authored games they talk to a Touch, like Game Link does.
		std::string profile = "{" + driverConfigLoader.info.driverName + "}/input/samsung_touch/samsung_touch_profile.json";
		bool wroteProfile = SetStringIfDifferent(container, vr::Prop_InputProfilePath_String, profile);
		bool wroteType = SetStringIfDifferent(container, vr::Prop_ControllerType_String, "samsung_touch");
		if(wroteProfile || wroteType){
			DriverLog("GalaxyXRControllerShim: Samsung input profile applied for %s (Game Link layout)", serial.c_str());
		}
	}else if(driverConfig.galaxyXr.nativeInputProfile){
		SyncTouchLayout();
		// the official native input profile: controller type
		// galaxy_xr_controller with Valve's own legacy bindings, remapping
		// and pose components. the grip-family components (handgrip,
		// openxr_grip, grip) are IDENTITY in our render model json: the raw
		// pose already carries the grip convention (gripConvention), so a
		// binding that selects /pose/handgrip (UE4 per-app bindings) or the
		// OpenXR grip pose lands on exactly the point SteamVR Home and
		// /pose/raw bindings use. note: the official remapping has no
		// oculus_touch layout, so user-made custom Touch bindings do not
		// auto-carry; per-game rebinding may be needed.
		std::string profile = "{" + driverConfigLoader.info.driverName + "}/input/galaxy_xr_controller_profile.json";
		bool wroteProfile = SetStringIfDifferent(container, vr::Prop_InputProfilePath_String, profile);
		bool wroteType = SetStringIfDifferent(container, vr::Prop_ControllerType_String, "galaxy_xr_controller");
		if(wroteProfile || wroteType){
			DriverLog("GalaxyXRControllerShim: native input profile applied for %s", serial.c_str());
		}
	}
}

bool GalaxyXRControllerShim::StillAuthorized(){
	if(!active){ return false; }
	if(galaxyLinkOwnership && !galaxyLinkOwnership->Owned()){
		DriverLog("GalaxyXRControllerShim: %s left the Steam Link epoch; restoring own writes", serial.c_str());
		if(haveBackup){
			vr::VRProperties()->SetStringProperty(container, vr::Prop_RenderModelName_String, origRenderModel.c_str());
			vr::VRProperties()->SetStringProperty(container, vr::Prop_InputProfilePath_String, origInputProfile.c_str());
			vr::VRProperties()->SetStringProperty(container, vr::Prop_ControllerType_String, origControllerType.c_str());
		}
		active = false;
		// the SAME controller object may be re-owned by a later fresh-evidence
		// epoch of its HMD lineage; RunFrame re-arms it then
		pendingObjectId = lastObjectId;
		return false;
	}
	return true;
}

void GalaxyXRControllerShim::RunFrame(){
	if(!active && pendingObjectId != vr::k_unTrackedDeviceIndexInvalid
			&& galaxyLinkOwnership && galaxyLinkOwnership->Owned()){
		uint32_t adoptedId = pendingObjectId;
		pendingObjectId = vr::k_unTrackedDeviceIndexInvalid;
		vr::EVRInitError adoptedError = vr::VRInitError_None;
		PosTrackedDeviceActivate(adoptedId, adoptedError);
	}
	if(!active || driverConfig.galaxyXr.controllerBypass || !StillAuthorized()){
		return;
	}
	if(!driverConfig.galaxyXr.nativeIdentity){
		return;
	}
	// config hot-reload: swap the model live when the variant changes.
	// 2026-11-29: only re-evaluate after a config/info publish (reload), not
	// every frame: TargetModelName() can scan and stat the rendermodels folder,
	// which cost ~0.4 ms per RunFrame while holding driverConfigLock.
	{
		const uint64_t generation = gxr::frameconfig::PublishGeneration().load(std::memory_order_acquire);
		if(generation != modelCheckGeneration){
			modelCheckGeneration = generation;
			if(TargetModelName() != appliedModel){
				ApplyIdentity();
				return;
			}
		}
	}
	// icon drift poll, ~1 Hz: re-assert if vrlink rewrote the status icons
	// behind us (see SetDeviceIcons). one property read per second.
	if(++iconPollFrames >= 90){
		iconPollFrames = 0;
		std::string ready = vr::VRProperties()->GetStringProperty(container, vr::Prop_NamedIconPathDeviceReady_String);
		if(ready != ExpectedReadyIcon(isLeft ? "left_galaxy_xr_status" : "right_galaxy_xr_status")){
			DriverLog("GalaxyXRControllerShim: status icons drifted for %s (now \"%s\"), re-asserting", serial.c_str(), ready.c_str());
			ApplyIdentity();
		}
	}
}

bool GalaxyXRControllerShim::PreTrackedDeviceDeactivate(){
	pendingObjectId = vr::k_unTrackedDeviceIndexInvalid; // the object is going away
	if(active && haveBackup){
		vr::VRProperties()->SetStringProperty(container, vr::Prop_RenderModelName_String, origRenderModel.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_InputProfilePath_String, origInputProfile.c_str());
		vr::VRProperties()->SetStringProperty(container, vr::Prop_ControllerType_String, origControllerType.c_str());
	}
	active = false;
	return true;
}

void GalaxyXRControllerShim::HandleEvent(const vr::VREvent_t &event){
	if(active && event.eventType == vr::VREvent_PropertyChanged && event.data.property.container == container
			&& StillAuthorized()){
		ApplyIdentity();
	}
}
