// Local validation only: extracted production startup and profile writer,
// in-memory IO, and the production journal's pure ownership operations.
// No live SteamVR settings, runtime, or files are accessed.
#include "Config/Config.h"
#include "Config/SdrColorPolicy.h"
#include "Config/VrlinkSettingsRouting.h"
#include "Config/SteamVRSettingsJournal.h"
#include "Config/StreamTiers.h"
#include "Driver/Hooking/VrlinkSettingsHook.h"
#include <atomic>
#include <algorithm>
#include <cstring>
#include <iostream>

Config driverConfig;
using gxrsettings::Json;
Json settings, journal;
int checks=0, failures=0, writes=0;
constexpr int kGalaxyXrRenderWidth=3552, kGalaxyXrRenderHeight=3840;
void Check(bool condition, const std::string& label) {
    ++checks;
    if(!condition) { ++failures; std::cerr << "FAIL: " << label << '\n'; }
}
void DriverLog(const char*, ...) {}
namespace fakejournal {
void Mutate(const char* section, const char* key, bool present, const Json& value) {
    if(present && settings.contains(section) && settings[section].contains(key) && settings[section][key]==value) return;
    if(!present && (!settings.contains(section) || !settings[section].contains(key))) return;
    gxrsettings::RecordChange(journal, settings, section, key, present, value);
    if(present) settings[section][key]=value;
    else settings[section].erase(key);
    ++writes;
}
void SetInt32(const char* s,const char* k,int32_t v,vr::EVRSettingsError* error=nullptr) { Mutate(s,k,true,v); if(error) *error=vr::VRSettingsError_None; }
void SetFloat(const char* s,const char* k,float v,vr::EVRSettingsError* error=nullptr) { Mutate(s,k,true,v); if(error) *error=vr::VRSettingsError_None; }
void SetBool(const char* s,const char* k,bool v,vr::EVRSettingsError* error=nullptr) { Mutate(s,k,true,v); if(error) *error=vr::VRSettingsError_None; }
void SetString(const char* s,const char* k,const char* v,vr::EVRSettingsError* error=nullptr) { Mutate(s,k,true,Json(v)); if(error) *error=vr::VRSettingsError_None; }
void RemoveKeyInSection(const char* s,const char* k,vr::EVRSettingsError* error) {
    Mutate(s,k,false,nullptr); if(error) *error=vr::VRSettingsError_None;
}
void RestoreOwnedMatching(const std::function<bool(const std::string&,const std::string&)>& select) {
    const Json entries=journal["entries"];
    for(const auto& section:entries.items()) for(const auto& key:section.value().items()) {
        bool present=false; Json value;
        if(select(section.key(),key.key()) && gxrsettings::PlanOwnedRestore(key.value(),settings,section.key(),key.key(),present,value))
            Mutate(section.key().c_str(),key.key().c_str(),present,value);
    }
}
void RestoreOwnedKey(const char* s,const char* k) {
    RestoreOwnedMatching([&](const std::string& section,const std::string& key) { return section==s && key==k; });
}
}
struct FakeSettings {
    bool GetBool(const char* s,const char* k,vr::EVRSettingsError* error) {
        const bool found=settings.contains(s)&&settings[s].contains(k)&&settings[s][k].is_boolean();
        *error=found?vr::VRSettingsError_None:vr::VRSettingsError_ReadFailed;
        return found?settings[s][k].get<bool>():false;
    }
    int32_t GetInt32(const char* s,const char* k,vr::EVRSettingsError* error) {
        const bool found=settings.contains(s)&&settings[s].contains(k)&&settings[s][k].is_number_integer();
        *error=found?vr::VRSettingsError_None:vr::VRSettingsError_ReadFailed;
        return found?settings[s][k].get<int32_t>():0;
    }
    uint32_t GetString(const char* s,const char* k,char* out,uint32_t len,vr::EVRSettingsError* error) {
        const bool found=settings.contains(s)&&settings[s].contains(k)&&settings[s][k].is_string();
        *error=found?vr::VRSettingsError_None:vr::VRSettingsError_ReadFailed;
        const std::string value=found?settings[s][k].get<std::string>():std::string();
        const uint32_t n=(uint32_t)(len?std::min<size_t>(value.size(),(size_t)len-1):0);
        if(len){ std::memcpy(out,value.data(),n); out[n]='\0'; }
        return n;
    }
};
FakeSettings* TestSettings() { static FakeSettings api; return &api; }
struct { bool done=false; } pathProbe;
gxr::Sdr10BaselinePolicy ResolveSdr10PolicyLocked() { return gxr::ResolveSdr10Policy(driverConfig); }
void ApplyNativeResolutionSetting() {}
#include "Startup.generated.h"

void Reset(bool profile,int original) {
    driverConfig=Config{};
    driverConfig.galaxyXr.vrlinkHeadsetProfile=profile;
    // Fixture baseline: most cases exercise explicit OFF transitions. The
    // shipped ON default has its own case in main().
    driverConfig.galaxyXr.sdr10Baseline=false;
    driverConfig.galaxyXr.profileSupports10bit=false;
    settings=Json::object();
    journal={{"schema",1},{"driver","GalaxyXRNative"},{"entries",Json::object()}};
    writes=0;
    if(original>=0) for(const auto& section:gxr::VrlinkCapabilitySections(true,"")) settings[section]["supports10bit"]=(original!=0);
}
void CheckValue(const std::vector<std::string>& sections,bool value,const std::string& label) {
    for(const auto& section:sections)
        Check(settings.contains(section)&&settings[section].contains("supports10bit")&&settings[section]["supports10bit"]==value,label+" "+section);
}
void CheckOriginal(const std::vector<std::string>& sections,int original,const std::string& label) {
    for(const auto& section:sections)
        Check(original<0?!settings[section].contains("supports10bit"):settings[section]["supports10bit"]==(original!=0),label+" "+section);
}
constexpr const char* kOverlayKeys[]={"debugRegionColoring","showAdvancedGraphs"};
void ResetOverlay(bool profile,int regionsOriginal,int graphsOriginal) {
    Reset(profile,-1);
    // Overlay-specific cases exercise the control with its Debug Mode
    // prerequisite enabled; the separate master-OFF case checks the gate.
    driverConfig.debugMode=true;
    const int originals[]={regionsOriginal,graphsOriginal};
    for(const auto& section:gxr::VrlinkTuningSections(true)) for(int key=0;key<2;++key)
        if(originals[key]>=0) settings[section][kOverlayKeys[key]]=(originals[key]!=0);
}
void CheckKeyOriginal(const std::vector<std::string>& sections,const char* key,int original,const std::string& label) {
    for(const auto& section:sections) {
        const bool present=settings.contains(section)&&settings[section].contains(key);
        Check(original<0?!present:(present&&settings[section][key]==(original!=0)),label+" "+section+"."+key);
    }
}
void CheckOverlay(const std::vector<std::string>& sections,int regions,int graphs,const std::string& label) {
    CheckKeyOriginal(sections,kOverlayKeys[0],regions,label);
    CheckKeyOriginal(sections,kOverlayKeys[1],graphs,label);
}
void CheckInt(const std::vector<std::string>& sections,const char* key,int value,const std::string& label) {
    for(const auto& section:sections)
        Check(settings.contains(section)&&settings[section].contains(key)&&settings[section][key]==value,
            label+" "+section+"."+key);
}
void GeometryRequests() {
    constexpr const char* bounds[]={"minStreamFormatWidth","maxStreamFormatWidth",
        "minNonFoveatedStreamFormatWidth","maxNonFoveatedStreamFormatWidth"};
    for(bool profile:{false,true}) for(int codec:{0,1,2}) for(int tile:{768,3072}) {
        Reset(profile,-1);
        auto& config=driverConfig.galaxyXr;
        config.streamQuality="custom";
        config.customStreamFormatWidth=tile;
        config.customBandwidthMbit=2500;
        config.customEncodeWidth=9001;
        driverConfig.streamFrame.nvencCodec=codec;
        Check(GalaxyXR_EffectiveTileWidth()==tile,"requested tile survives resolver for every codec");
        Check(GalaxyXR_EffectiveBandwidthMbit()==2500,"requested bandwidth above old ceiling survives resolver");
        GalaxyXR_EarlyApplyVrlinkSettings();
        const auto tuning=gxr::VrlinkTuningSections(profile);
        CheckInt(tuning,"streamFormatWidth",tile,"requested tile reaches SteamVR IO");
        CheckInt(tuning,"encodeWidth",9001,"custom encode width above old ceiling survives");
        CheckInt(tuning,"targetBandwidth",2500,"requested bandwidth reaches pacer");
        CheckInt(tuning,"recommendedBandwidthMbit",2500,"requested bandwidth recommendation stays identical");
        // Baseline owns profile enable; the route still follows the saved
        // profile switch. These profile keys describe a request, not GPU caps.
        // Geometry is independent of the codec; use HEVC so the H.264 gate
        // cannot suppress the baseline this block is exercising.
        driverConfig.streamFrame.nvencCodec=0;
        driverConfig.galaxyXr.sdr10Baseline=true;
        ApplyHeadsetProfileSetting("",ResolveSdr10PolicyLocked());
        for(const char* key:bounds)
            CheckInt(gxr::VrlinkCapabilitySections(profile,""),key,tile,"fixed profile bounds match requested tile");

        // 2026-11-17: Max Bitrate is the only bandwidth source (the retired
        // Advanced bandwidth override is folded into it by the loader); a value
        // the owner requested reaches the writer unclamped and is never
        // replaced by a default here.
        config.customBandwidthMbit=3001;
        ApplyStreamQualitySetting();
        CheckInt(tuning,"targetBandwidth",3001,"Max Bitrate reaches the pacer without clamp");
        config.customBandwidthMbit=-7;
        Check(GalaxyXR_EffectiveBandwidthMbit()==-7,"invalid negative Max Bitrate reaches validator unchanged");
        ApplyStreamQualitySetting();
        CheckInt(tuning,"targetBandwidth",-7,"invalid Max Bitrate is never replaced by a default in writer");
        config.customBandwidthMbit=2500;
        Check(GalaxyXR_EffectiveBandwidthMbit()==2500,"Max Bitrate alone drives the requested budget");
    }

    // The old value-list restoration missed arbitrary prior requests when
    // the saved values changed at the same time as leaving custom mode.
    Reset(true,-1);
    auto& config=driverConfig.galaxyXr;
    config.streamQuality="custom";
    config.customStreamFormatWidth=3073;
    config.customBandwidthMbit=2511;
    config.customEncodeWidth=9001;
    const auto tuning=gxr::VrlinkTuningSections(true);
    for(const auto& section:tuning) settings[section]["streamFormatWidth"]=1234;
    ApplyStreamQualitySetting();
    config.streamQuality="unknown";
    config.customStreamFormatWidth=768;
    config.customBandwidthMbit=600;
    config.customEncodeWidth=1200;
    Check(GalaxyXR_EffectiveTileWidth()==1536 && GalaxyXR_EffectiveBandwidthMbit()==350,
        "unrecognized streamQuality applies the native default tile and bandwidth");
    ApplyStreamQualitySetting();
    CheckInt(tuning,"streamFormatWidth",1234,"leaving mode restores original arbitrary width");
    for(const auto& section:tuning)
        Check(!settings[section].contains("targetBandwidth"),"leaving mode removes only owned bandwidth");

    // A simultaneous profile-disable/tile change restores the previous
    // requested bounds. A subsequent external edit remains user-owned.
    Reset(true,-1);
    config.customStreamFormatWidth=3073;
    const auto capabilities=gxr::VrlinkCapabilitySections(true,"");
    for(const auto& section:capabilities) for(const char* key:bounds) settings[section][key]=1234;
    auto policy=ResolveSdr10PolicyLocked(); policy.profileEnabled=true;
    ApplyHeadsetProfileSetting("",policy);
    for(const auto& section:capabilities) settings[section]["minStreamFormatWidth"]=2222;
    config.customStreamFormatWidth=768;
    policy.profileEnabled=false;
    ApplyHeadsetProfileSetting("",policy);
    CheckInt(capabilities,"minStreamFormatWidth",2222,"profile restore preserves external edit");
    for(const char* key:{"maxStreamFormatWidth","minNonFoveatedStreamFormatWidth","maxNonFoveatedStreamFormatWidth"})
        CheckInt(capabilities,key,1234,"profile disable restores old arbitrary bounds after tile change");
}
int main() {
    for(bool profile : {false, true}) {
        Reset(profile, -1);
        driverConfig.galaxyXr.profileSupports10bit = true;
        driverConfig.galaxyXr.sdr10Baseline = false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(gxr::VrlinkCapabilitySections(profile, ""), true,
            "explicit 10-bit compatibility request remains effective with baseline OFF");
    }
    // 2026-10-23 (owner directive): the shipped default is ON. The startup
    // writer must request supports10bit without a stored key, and an H.264
    // selection must suppress it so the disabled GUI switch agrees.
    for(bool profile : {false, true}) {
        Reset(profile, -1);
        driverConfig = Config{};
        driverConfig.galaxyXr.vrlinkHeadsetProfile = profile;
        Check(driverConfig.galaxyXr.sdr10Baseline, "default config has the SDR10 baseline ON");
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(gxr::VrlinkCapabilitySections(profile, ""), true,
            "default baseline requests supports10bit at startup");
        driverConfig.streamFrame.nvencCodec = 1;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(gxr::VrlinkCapabilitySections(profile, ""), false,
            "H.264 suppresses the default supports10bit request");
        driverConfig.galaxyXr.profileSupports10bit = true;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(gxr::VrlinkCapabilitySections(profile, ""), true,
            "H.264 keeps an explicit advanced capability request user-owned");
    }
    GeometryRequests();
    for(bool profile:{false,true}) {
        // 2026-11-30: Debug Mode OFF gates the region tint only. An explicit
        // showAdvancedGraphs key is the user's opt-in and is written.
        ResetOverlay(profile,1,0);
        driverConfig.debugMode=false;
        driverConfig.galaxyXr.vrlinkDebugOverlay=true;
        driverConfig.galaxyXr.vrlinkExtraKeys={{"debugRegionColoring",'b',1.0},{"showAdvancedGraphs",'b',1.0}};
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckOverlay(gxr::VrlinkTuningSections(profile),0,1,"Debug Mode OFF gates the region tint, explicit graphs key is honored");
        // Without an explicit key the driver leaves showAdvancedGraphs alone.
        ResetOverlay(profile,1,0);
        driverConfig.debugMode=false;
        driverConfig.galaxyXr.vrlinkDebugOverlay=true;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckOverlay(gxr::VrlinkTuningSections(profile),0,0,"Debug Mode OFF without an explicit key never forces graphs");
    }
    // Driver 2.3.0 forced showAdvancedGraphs into the per-headset section, where
    // it beats SteamVR's driver_vrlink toggle. The journaled value is released
    // (original restored), a later user edit or an un-journaled value is kept.
    for(bool profile:{false,true}) for(int original:{-1,0,1}) for(bool debugMode:{false,true}) for(bool overlay:{false,true}) {
        // ApplyDebugModePolicy forces the overlay off while Debug Mode is off.
        if(!debugMode&&overlay) continue;
        ResetOverlay(profile,-1,original);
        driverConfig.debugMode=debugMode;
        driverConfig.galaxyXr.vrlinkDebugOverlay=overlay;
        const auto sections=gxr::VrlinkTuningSections(profile);
        for(const auto& section:sections) fakejournal::SetBool(section.c_str(),"showAdvancedGraphs",overlay&&debugMode);
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckKeyOriginal(sections,"showAdvancedGraphs",original,"legacy forced graphs value is released to the original");
        const int quiet=writes;
        GalaxyXR_EarlyApplyVrlinkSettings();
        Check(writes==quiet,"graphs release is idempotent");
        // The driver writes the region tint itself, never the graphs.
        CheckKeyOriginal(sections,"debugRegionColoring",overlay&&debugMode?1:0,"region tint follows overlay and Debug Mode");
    }
    for(bool profile:{false,true}) {
        ResetOverlay(profile,-1,-1);
        driverConfig.debugMode=true;
        const auto sections=gxr::VrlinkTuningSections(profile);
        for(const auto& section:sections) fakejournal::SetBool(section.c_str(),"showAdvancedGraphs",false);
        for(const auto& section:sections) settings[section]["showAdvancedGraphs"]=true; // user edit after our write
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckKeyOriginal(sections,"showAdvancedGraphs",1,"user edit of showAdvancedGraphs is never reverted");
    }
    // Cold-start and ON -> OFF, all identity routes, legacy stored true,
    // original absent/false/true, idempotence and uninstall restoration.
    for(bool profile:{false,true}) for(int original:{-1,0,1}) {
        Reset(profile,original);
        const auto earlySections=gxr::VrlinkCapabilitySections(profile,"");
        driverConfig.galaxyXr.sdr10Baseline=false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(earlySections,false,"cold OFF");
        driverConfig.galaxyXr.sdr10Baseline=true;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(earlySections,true,"ON");
        driverConfig.galaxyXr.sdr10Baseline=false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckValue(earlySections,false,"ON -> OFF");
        const int before=writes;
        GalaxyXR_EarlyApplyVrlinkSettings();
        Check(writes==before,"repeated OFF startup is idempotent");
        fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
        CheckOriginal(earlySections,original,"uninstall restores original");
        for(const auto& model:{"xrvst2ue"}) {
            Reset(profile,original);
            const auto sections=gxr::VrlinkCapabilitySections(profile,model);
            driverConfig.galaxyXr.sdr10Baseline=true;
            RestoreInactiveVrlinkSettings(model);
            ApplyHeadsetProfileSetting(model,ResolveSdr10PolicyLocked());
            CheckValue(sections,true,std::string("activation ON ")+model);
            driverConfig.galaxyXr.sdr10Baseline=false;
            ApplyHeadsetProfileSetting(model,ResolveSdr10PolicyLocked());
            CheckValue(sections,false,std::string("activation OFF ")+model);
            fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
            CheckOriginal(sections,original,std::string("activation uninstall ")+model);
        }
    }
    // Actual expert writer remains last; supports10bit value/removal is
    // authoritative in the destinations selected by the existing route.
    for(bool profile:{false,true}) for(int extra:{-1,0,1}) {
        Reset(profile,-1);
        driverConfig.galaxyXr.vrlinkExtraKeys={{"supports10bit",extra<0?'x':'b',static_cast<double>(extra)}};
        for(bool baseline:{true,false}) {
            driverConfig.galaxyXr.sdr10Baseline=baseline;
            GalaxyXR_EarlyApplyVrlinkSettings();
            CheckOriginal(gxr::VrlinkTuningSections(profile),extra,"expert value/removal wins at startup");
        }
    }
    // Pure journal recovery must preserve user edits/deletions made after
    // the OFF write, including a manually restored true value.
    for(bool deleted:{false,true}) {
        Reset(true,-1);
        driverConfig.galaxyXr.sdr10Baseline=false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        for(const auto& section:gxr::VrlinkCapabilitySections(true,"")) {
            if(deleted) settings[section].erase("supports10bit");
            else settings[section]["supports10bit"]=true;
        }
        fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
        CheckOriginal(gxr::VrlinkCapabilitySections(true,""),deleted?-1:1,"recovery preserves later user edit");
    }

    // 2026-09-25: the region tint OFF must be an explicit journaled false,
    // including when its original was true. Recovery alone is not OFF.
    // 2026-11-30: showAdvancedGraphs is not driver-owned; its original stays.
    for(bool profile:{false,true}) for(int regionsOriginal:{-1,0,1}) for(int graphsOriginal:{-1,0,1}) {
        ResetOverlay(profile,regionsOriginal,graphsOriginal);
        const auto sections=gxr::VrlinkTuningSections(profile);
        driverConfig.galaxyXr.vrlinkDebugOverlay=false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckOverlay(sections,0,graphsOriginal,"overlay cold OFF");
        driverConfig.galaxyXr.vrlinkDebugOverlay=true;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckOverlay(sections,1,graphsOriginal,"overlay ON");
        const int onWrites=writes;
        GalaxyXR_EarlyApplyVrlinkSettings();
        Check(writes==onWrites,"repeated overlay ON startup is idempotent");
        driverConfig.galaxyXr.vrlinkDebugOverlay=false;
        GalaxyXR_EarlyApplyVrlinkSettings();
        CheckOverlay(sections,0,graphsOriginal,"overlay ON -> OFF");
        const int offWrites=writes;
        GalaxyXR_EarlyApplyVrlinkSettings();
        Check(writes==offWrites,"repeated overlay OFF startup is idempotent");
        fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
        CheckOverlay(gxr::VrlinkTuningSections(true),regionsOriginal,graphsOriginal,
            "overlay recovery restores originals and preserves inactive destinations");
    }
    // Both overlay keys retain their independent expert value/removal, even
    // across OFF -> ON -> OFF. The original values survive those overrides.
    for(bool profile:{false,true}) for(int regionsExtra:{-1,0,1}) for(int graphsExtra:{-1,0,1}) {
        ResetOverlay(profile,1,0);
        driverConfig.galaxyXr.vrlinkExtraKeys={
            {kOverlayKeys[0],regionsExtra<0?'x':'b',static_cast<double>(regionsExtra)},
            {kOverlayKeys[1],graphsExtra<0?'x':'b',static_cast<double>(graphsExtra)}};
        for(bool overlay:{false,true,false}) {
            driverConfig.galaxyXr.vrlinkDebugOverlay=overlay;
            GalaxyXR_EarlyApplyVrlinkSettings();
            CheckOverlay(gxr::VrlinkTuningSections(profile),regionsExtra,graphsExtra,
                "overlay explicit values/removals win at startup");
        }
        fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
        CheckOverlay(gxr::VrlinkTuningSections(true),1,0,"overlay expert recovery preserves originals");
    }
    // Recovery only restores unchanged owned values. Edit/delete one overlay
    // key externally and verify its sibling still restores independently.
    for(bool profile:{false,true}) for(int original:{-1,0,1}) for(bool overlay:{false,true})
        for(bool deleted:{false,true}) for(int editedKey=0;editedKey<2;++editedKey) {
        ResetOverlay(profile,original,original);
        const auto sections=gxr::VrlinkTuningSections(profile);
        driverConfig.galaxyXr.vrlinkDebugOverlay=overlay;
        GalaxyXR_EarlyApplyVrlinkSettings();
        for(const auto& section:sections) {
            if(deleted) settings[section].erase(kOverlayKeys[editedKey]);
            else settings[section][kOverlayKeys[editedKey]]=!overlay;
        }
        fakejournal::RestoreOwnedMatching([](const auto&,const auto&) { return true; });
        CheckKeyOriginal(sections,kOverlayKeys[editedKey],deleted?-1:static_cast<int>(!overlay),
            "overlay recovery preserves external edit/deletion");
        CheckKeyOriginal(sections,kOverlayKeys[1-editedKey],original,"overlay untouched sibling restores");
    }
    // 2026-11-06 routing: the production startup/activation writers (stream
    // tier, profile, geometry, overlay, expert keys, 10-bit) write ONLY to the
    // canonical vrlink_xrvst2ue profile. driver_vrlink and any foreign
    // vrlink_<model> section stay byte-untouched for every model/route, and a
    // pre-existing foreign section is never created, edited or cleaned.
    for(bool profile:{false,true}) for(const char* model:{"","xrvst2ue","Oculus Quest Pro","PICO 4 Pro"}) {
        Reset(profile,-1);
        driverConfig.debugMode=true;
        driverConfig.galaxyXr.nativeResolution=true;
        driverConfig.galaxyXr.streamQuality="custom";
        driverConfig.galaxyXr.vrlinkDebugOverlay=true;
        driverConfig.galaxyXr.vrlinkMaxVideoQueueLatencyUs=20000;
        driverConfig.galaxyXr.vrlinkBackoffRecoveryCoefficient=0.5;
        driverConfig.galaxyXr.vrlinkExtraKeys={{"targetBandwidth",'i',900},{"enable",'b',0},{"customFlag",'b',1}};
        settings["vrlink_Oculus Quest Pro"]["supports10bit"]=true;
        settings["driver_vrlink"]["enable"]=true;
        const Json foreign=settings;
        GalaxyXR_EarlyApplyVrlinkSettings();
        RestoreInactiveVrlinkSettings(model);
        ApplyHeadsetProfileSetting(model,ResolveSdr10PolicyLocked());
        ApplyVrlinkExtraKeys();
        Check(settings["driver_vrlink"]==foreign["driver_vrlink"],std::string("driver_vrlink is never written, including lifecycle keys, model=")+model);
        Check(settings["vrlink_Oculus Quest Pro"]==foreign["vrlink_Oculus Quest Pro"],std::string("a foreign vrlink_<model> section is never written, model=")+model);
        Check(!settings.contains("vrlink_PICO 4 Pro")&&!settings.contains("vrlink_Patched"),"no foreign-model section is created");
        Check(settings.contains("vrlink_xrvst2ue")&&settings["vrlink_xrvst2ue"]["targetBandwidth"]==900,"explicit expert value reaches the canonical profile only");
        Check(settings["vrlink_xrvst2ue"].contains("customFlag"),"unknown explicit expert key stays in the canonical profile");
    }
    // Legacy writes this driver journaled into the shared section or a foreign
    // model section are restored; a value edited afterwards, a lifecycle key
    // and an un-journaled foreign key are preserved.
    {
        Reset(true,-1);
        settings["driver_vrlink"]={{"targetBandwidth",111},{"streamFormatWidth",1024},{"enable",true},{"foreignKey",5}};
        settings["vrlink_Patched"]["supports10bit"]=false;
        gxrsettings::RecordChange(journal,settings,"driver_vrlink","targetBandwidth",true,350);
        settings["driver_vrlink"]["targetBandwidth"]=350;
        gxrsettings::RecordChange(journal,settings,"driver_vrlink","streamFormatWidth",true,1536);
        settings["driver_vrlink"]["streamFormatWidth"]=1536;
        gxrsettings::RecordChange(journal,settings,"vrlink_Patched","supports10bit",true,true);
        settings["vrlink_Patched"]["supports10bit"]=true;
        settings["driver_vrlink"]["streamFormatWidth"]=2222; // user edit after our write
        RestoreInactiveVrlinkSettings("xrvst2ue");
        Check(settings["driver_vrlink"]["targetBandwidth"]==111,"unchanged legacy shared-section write is restored to its original");
        Check(settings["driver_vrlink"]["streamFormatWidth"]==2222,"a later user edit of a legacy key is preserved");
        Check(settings["driver_vrlink"]["enable"]==true&&settings["driver_vrlink"]["foreignKey"]==5,"lifecycle and un-journaled foreign keys are preserved");
        Check(settings["vrlink_Patched"]["supports10bit"]==false,"unchanged legacy foreign-model write is restored");
    }
    std::cout << "SDR10 actual startup writer: " << checks << " checks, " << failures << " failures\n";
    return failures?1:0;
}
