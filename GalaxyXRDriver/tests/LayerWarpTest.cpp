// Pixel-level test of the foveal inset on a WARP (software) D3D11 device.
//
// It runs the REAL production path: FrameProcessor::ProcessSceneLayer ->
// ProcessLayerEyes -> ProcessEye, compiled from FrameProcessor.cpp, with the
// real vrlink_layer_ps.hlsl read from the resource directory given on the
// command line. Layers are real legacy-shared textures opened by the
// processor's own device, the sync texture is a real keyed mutex, and the
// result is read back from the layer textures like vrlink would see them.
//
// Not covered here (see tools/Test-LayerWarp.ps1 and the report): the
// FrameComponentShim routing around it, zero-copy v3, the FXAA quality
// pre-pass and a real GPU's sharing/timing behaviour.
//
// usage: LayerWarpTest <resourcesDir> [--no-inset] [--baseline <resourcesDirOfPreChangeShader>]
//   resourcesDir contains shaders/d3d11/vrlink_layer_ps.hlsl
#include "../src/Driver/FrameProcessor.h"
#include "../src/Driver/NvencTap.h"
#include "../src/Driver/NvencPostPack.h"
#include "../src/Driver/ReconLogger.h"
#include "../src/Driver/ZeroCopy.h"
#include "../src/Config/ConfigLoader.h"
#include <d3d11.h>
#include <dxgi.h>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

// ---- link-time substitutes for everything outside FrameProcessor.cpp ----
namespace {
int checks = 0;
int failures = 0;
std::vector<std::string> driverLog;

void Check(bool condition, const std::string &description){
	++checks;
	if(!condition){
		++failures;
		std::cerr << "FAIL: " << description << '\n';
	}
}
}

NvencTap& NvencTap::Get(){ static NvencTap tap; return tap; }
void NvencTap::SetConfig(const NvencTapConfig&){}
void NvencTap::TryInstall(){}
void NvencTap::MaybeHeartbeat(){}
void NvencPostPack::SetConfig(const NvencPostPackConfig&){}
int GalaxyXR_EffectiveBandwidthMbit(){ return 432; }
int GalaxyXR_EffectiveTileWidth(){ return 1536; }
ConfigLoader driverConfigLoader;
void DriverLog(const char* format, ...){
	char buffer[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	driverLog.push_back(buffer);
}
ReconLogger& ReconLogger::Get(){ static ReconLogger instance; return instance; }
void ReconLogger::NoteProcessingDevice(ID3D11Device*){}
void ReconLogger::InstallOnce(ID3D11DeviceContext*){}
void ReconLogger::NoteLayerDimensions(uint32_t, uint32_t){}
void ReconLogger::ResetSuppression(){}
ZeroCopyV3& ZeroCopyV3::Get(){ static ZeroCopyV3 instance; return instance; }
void ZeroCopyV3::SetProcessingDevice(ID3D11Device*){}
void ZeroCopyV3::PublishShadow(uint64_t, HANDLE){}
void ZeroCopyV3::MarkFresh(uint64_t){}
void ZeroCopyV3::EvictSource(uint64_t){}
void ZeroCopyV3::EvictAll(){}
void ZeroCopyV3::MaybeHeartbeat(){}

// ---- the driver finds its GPU through the HMD's adapter luid property ----
namespace {
uint64_t adapterLuid = 0;

class MockProperties : public vr::IVRProperties {
public:
	vr::ETrackedPropertyError ReadPropertyBatch(vr::PropertyContainerHandle_t, vr::PropertyRead_t* batch, uint32_t count) override {
		for(uint32_t i = 0; i < count; i++){
			batch[i].unRequiredBufferSize = sizeof(uint64_t);
			if(batch[i].pvBuffer && batch[i].unBufferSize >= sizeof(uint64_t)){
				memcpy(batch[i].pvBuffer, &adapterLuid, sizeof(uint64_t));
				batch[i].unTag = vr::k_unUint64PropertyTag;
				batch[i].eError = vr::TrackedProp_Success;
			}else{
				batch[i].eError = vr::TrackedProp_BufferTooSmall;
			}
		}
		return vr::TrackedProp_Success;
	}
	vr::ETrackedPropertyError WritePropertyBatch(vr::PropertyContainerHandle_t, vr::PropertyWrite_t*, uint32_t) override { return vr::TrackedProp_Success; }
	const char* GetPropErrorNameFromEnum(vr::ETrackedPropertyError) override { return "mock"; }
	vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t) override { return 1; }
};

class MockContext : public vr::IVRDriverContext {
public:
	MockProperties properties;
	void* GetGenericInterface(const char* version, vr::EVRInitError* error) override {
		if(strcmp(version, vr::IVRProperties_Version) == 0){
			if(error){ *error = vr::VRInitError_None; }
			return &properties;
		}
		if(error){ *error = vr::VRInitError_Init_InterfaceNotFound; }
		return nullptr;
	}
	vr::DriverHandle_t GetDriverHandle() override { return 1; }
};

// ---- sRGB, to state expected pixels independently of the shader ----
double Decode(double c){ return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
double Encode(double l){ return l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1.0 / 2.4) - 0.055; }

constexpr int kSize = 256;       // full view and inset are the same size
constexpr int kGreenIn = 180;    // constant green of the test pattern
constexpr double kGreenMul = 0.5;
const vr::VRTextureBounds_t kFullBounds = { 0.0f, 0.0f, 1.0f, 1.0f };

// The two eyes differ in everything an eye mix-up could hide behind: the
// pattern (right is mirrored), the inset placement and the alignment, so a
// swapped per-eye source or placement produces visibly wrong pixels.
struct EyeSpec {
	vr::VRTextureBounds_t placement;
	bool mirror;     // R = 255 * (1 - u) instead of 255 * u
	double align;    // alignment (view units) at scenario scale 1
};
const EyeSpec kEye[2] = {
	{ { 0.30f, 0.35f, 0.60f, 0.65f }, false, 0.05 },
	{ { 0.45f, 0.20f, 0.80f, 0.55f }, true, -0.04 },
};

struct Layer {
	ID3D11Texture2D* texture = nullptr;
	HANDLE handle = nullptr;
};

struct Rig {
	ID3D11Device* device = nullptr;
	ID3D11DeviceContext* context = nullptr;
	ID3D11Texture2D* sync = nullptr;
	IDXGIKeyedMutex* mutex = nullptr;
	HANDLE syncHandle = nullptr;
};

bool MakeRig(Rig &rig, IDXGIAdapter1* adapter){
	D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	if(FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, &level, 1, D3D11_SDK_VERSION, &rig.device, nullptr, &rig.context))){
		return false;
	}
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = 4; desc.Height = 4; desc.MipLevels = 1; desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
	if(FAILED(rig.device->CreateTexture2D(&desc, nullptr, &rig.sync))){ return false; }
	if(FAILED(rig.sync->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)&rig.mutex))){ return false; }
	IDXGIResource* dxgi = nullptr;
	if(FAILED(rig.sync->QueryInterface(__uuidof(IDXGIResource), (void**)&dxgi))){ return false; }
	const bool ok = SUCCEEDED(dxgi->GetSharedHandle(&rig.syncHandle)) && rig.syncHandle;
	dxgi->Release();
	return ok;
}

// one legacy-shared layer texture; more than one slice makes it an array
bool MakeLayer(Rig &rig, const std::vector<std::vector<uint8_t>> &slices, Layer &layer){
	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = kSize; desc.Height = kSize; desc.MipLevels = 1; desc.ArraySize = (UINT)slices.size();
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	desc.SampleDesc.Count = 1;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
	std::vector<D3D11_SUBRESOURCE_DATA> data(slices.size());
	for(size_t i = 0; i < slices.size(); i++){ data[i] = { slices[i].data(), (UINT)(kSize * 4), 0 }; }
	if(FAILED(rig.device->CreateTexture2D(&desc, data.data(), &layer.texture))){ return false; }
	IDXGIResource* dxgi = nullptr;
	if(FAILED(layer.texture->QueryInterface(__uuidof(IDXGIResource), (void**)&dxgi))){ return false; }
	const bool ok = SUCCEEDED(dxgi->GetSharedHandle(&layer.handle)) && layer.handle;
	dxgi->Release();
	return ok;
}

// what an app would render: a view-space pattern. R follows the horizontal
// view position (mirrored for the right eye), B the vertical, G is constant.
// The inset renders the SAME function over its placement, finer sampled.
std::vector<uint8_t> Pattern(double u0, double v0, double u1, double v1, bool mirror){
	std::vector<uint8_t> rgba(kSize * kSize * 4);
	for(int y = 0; y < kSize; y++){
		for(int x = 0; x < kSize; x++){
			const double u = u0 + (x + 0.5) / kSize * (u1 - u0);
			const double v = v0 + (y + 0.5) / kSize * (v1 - v0);
			uint8_t* p = &rgba[(size_t)(y * kSize + x) * 4];
			p[0] = (uint8_t)std::lround(255.0 * (mirror ? 1.0 - u : u));
			p[1] = (uint8_t)kGreenIn;
			p[2] = (uint8_t)std::lround(255.0 * v);
			p[3] = 255;
		}
	}
	return rgba;
}
std::vector<uint8_t> FullPattern(int eye){ return Pattern(0, 0, 1, 1, kEye[eye].mirror); }
std::vector<uint8_t> InsetPattern(int eye){
	const vr::VRTextureBounds_t &p = kEye[eye].placement;
	return Pattern(p.uMin, p.vMin, p.uMax, p.vMax, kEye[eye].mirror);
}

std::vector<uint8_t> ReadBack(Rig &rig, Layer &layer, int slice){
	D3D11_TEXTURE2D_DESC desc = {};
	layer.texture->GetDesc(&desc);
	const UINT subresource = D3D11CalcSubresource(0, (UINT)slice, desc.MipLevels);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = 0;
	desc.MiscFlags = 0;
	desc.ArraySize = 1;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ID3D11Texture2D* staging = nullptr;
	std::vector<uint8_t> out;
	if(FAILED(rig.device->CreateTexture2D(&desc, nullptr, &staging))){ return out; }
	rig.context->CopySubresourceRegion(staging, 0, 0, 0, 0, layer.texture, subresource, nullptr);
	D3D11_MAPPED_SUBRESOURCE mapped = {};
	if(SUCCEEDED(rig.context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))){
		out.resize((size_t)kSize * kSize * 4);
		for(int y = 0; y < kSize; y++){
			memcpy(&out[(size_t)y * kSize * 4], (const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch, (size_t)kSize * 4);
		}
		rig.context->Unmap(staging, 0);
	}
	staging->Release();
	return out;
}

// how the app hands the layers over
//   Separate    one texture per eye and layer (what vrlink streams today)
//   Array       one 2-slice array per layer, slice = eye (single-pass instanced apps)
//   SharedFlat  one NON-array texture per layer shared by both eyes
enum class Kind { Separate, Array, SharedFlat };

struct Frame {
	Kind kind = Kind::Separate;
	Layer full[2], inset[2];   // [1] stays empty for the shared kinds
	vr::VRTextureBounds_t fullBounds[2] = { kFullBounds, kFullBounds };
	std::vector<uint8_t> fullOut[2], insetOut[2], insetIn[2];

	Layer& FullFor(int eye){ return kind == Kind::Separate ? full[eye] : full[0]; }
	Layer& InsetFor(int eye){ return kind == Kind::Separate ? inset[eye] : inset[0]; }
	int Slice(int eye) const { return kind == Kind::Array ? eye : 0; }
};

bool MakeFrame(Rig &rig, Kind kind, Frame &frame){
	frame.kind = kind;
	for(int eye = 0; eye < 2; eye++){ frame.insetIn[eye] = InsetPattern(eye); }
	switch(kind){
		case Kind::Separate:
			return MakeLayer(rig, { FullPattern(0) }, frame.full[0]) && MakeLayer(rig, { FullPattern(1) }, frame.full[1])
				&& MakeLayer(rig, { InsetPattern(0) }, frame.inset[0]) && MakeLayer(rig, { InsetPattern(1) }, frame.inset[1]);
		case Kind::Array:
			return MakeLayer(rig, { FullPattern(0), FullPattern(1) }, frame.full[0])
				&& MakeLayer(rig, { InsetPattern(0), InsetPattern(1) }, frame.inset[0]);
		case Kind::SharedFlat:
			frame.fullBounds[0] = { 0.0f, 0.0f, 0.5f, 1.0f };
			frame.fullBounds[1] = { 0.5f, 0.0f, 1.0f, 1.0f };
			return MakeLayer(rig, { FullPattern(0) }, frame.full[0]) && MakeLayer(rig, { InsetPattern(0) }, frame.inset[0]);
	}
	return false;
}

void ReleaseFrame(Frame &frame){
	for(Layer* layer : { &frame.full[0], &frame.full[1], &frame.inset[0], &frame.inset[1] }){
		if(layer->texture){ layer->texture->Release(); layer->texture = nullptr; }
	}
}

// tint (colour proof), per-eye alignment (scaled) and k1 (the warps), CAS / FXAA
FrameProcessSettings MakeSettings(double alignScale, double k1, bool sharpen = false){
	FrameProcessSettings settings;
	settings.applyColor = true;
	settings.config.enable = true;
	settings.config.syncTimeoutMs = 500;
	settings.policy.colorMultiplier.g = kGreenMul;
	settings.config.alignment.leftH = kEye[0].align * alignScale;
	settings.config.alignment.rightH = kEye[1].align * alignScale;
	settings.config.k1 = k1;
	settings.remapActive = alignScale != 0 || k1 != 0;
	if(sharpen){
		settings.config.cas.enable = true;
		settings.config.cas.strength = 0.5;
		settings.config.fxaaMode = 1;
	}
	return settings;
}

vr::SharedTextureHandle_t Handle(const Layer &layer){ return (vr::SharedTextureHandle_t)(uintptr_t)layer.handle; }

bool Run(Rig &rig, FrameProcessor &processor, Frame &frame, const FrameProcessSettings &settings, bool withInset){
	FovealInset inset;
	inset.left = Handle(frame.InsetFor(0));
	inset.right = Handle(frame.InsetFor(1));
	inset.leftPlacement = kEye[0].placement;
	inset.rightPlacement = kEye[1].placement;
	const bool ok = processor.ProcessSceneLayer(Handle(frame.FullFor(0)), Handle(frame.FullFor(1)),
		frame.fullBounds[0], frame.fullBounds[1], (vr::SharedTextureHandle_t)(uintptr_t)rig.syncHandle,
		settings, withInset ? &inset : nullptr);
	// order our reads after the processor's writes, as vrlink does
	if(rig.mutex->AcquireSync(0, 5000) == S_OK){
		for(int eye = 0; eye < 2; eye++){
			frame.fullOut[eye] = ReadBack(rig, frame.FullFor(eye), frame.Slice(eye));
			frame.insetOut[eye] = ReadBack(rig, frame.InsetFor(eye), frame.Slice(eye));
		}
		rig.mutex->ReleaseSync(0);
	}
	return ok;
}

double Px(const std::vector<uint8_t> &image, int x, int y, int channel){
	return image.empty() ? -1000.0 : (double)image[((size_t)y * kSize + x) * 4 + channel];
}

double ExpectedGreen(){ return 255.0 * Encode(kGreenMul * Decode(kGreenIn / 255.0)); }

// view position of a layer pixel
void ViewOfFull(int x, int y, double &u, double &v){ u = (x + 0.5) / kSize; v = (y + 0.5) / kSize; }
void ViewOfInset(int eye, int x, int y, double &u, double &v){
	const vr::VRTextureBounds_t &p = kEye[eye].placement;
	u = p.uMin + (x + 0.5) / kSize * (p.uMax - p.uMin);
	v = p.vMin + (y + 0.5) / kSize * (p.vMax - p.vMin);
}

bool Within(double a, double b, double tolerance){ return std::fabs(a - b) <= tolerance; }

// expected red at view position u when the image is shifted by `shift`
double IdealRed(int eye, double u, double shift){
	const double source = u - shift;
	return 255.0 * (kEye[eye].mirror ? 1.0 - source : source);
}

// worst deviation of a layer from the ideal pattern, over a pixel grid
struct Deviation { double red = 0, green = 0, blue = 0; };
Deviation FromIdeal(const std::vector<uint8_t> &image, int eye, bool inset, double shift, int lo, int hi){
	Deviation worst;
	for(int y = lo; y < hi; y += 3){
		for(int x = lo; x < hi; x += 3){
			double u, v;
			if(inset){ ViewOfInset(eye, x, y, u, v); }else{ ViewOfFull(x, y, u, v); }
			worst.red = std::fmax(worst.red, std::fabs(Px(image, x, y, 0) - IdealRed(eye, u, shift)));
			worst.green = std::fmax(worst.green, std::fabs(Px(image, x, y, 1) - ExpectedGreen()));
			worst.blue = std::fmax(worst.blue, std::fabs(Px(image, x, y, 2) - 255.0 * v));
		}
	}
	return worst;
}

// inset pixels against the full view's output at the SAME view position
double WorstInsetVsFull(const Frame &frame, int eye){
	double worst = 0;
	for(int y = 4; y < kSize - 4; y += 3){
		for(int x = 4; x < kSize - 4; x += 3){
			double u, v;
			ViewOfInset(eye, x, y, u, v);
			const int fx = (int)(u * kSize), fy = (int)(v * kSize);
			for(int channel = 0; channel < 3; channel++){
				worst = std::fmax(worst, std::fabs(Px(frame.insetOut[eye], x, y, channel) - Px(frame.fullOut[eye], fx, fy, channel)));
			}
		}
	}
	return worst;
}

// pixels the alignment pushes past the inset's own texture: the strip on the
// side the sampling moves towards. The clamp sampler would smear the edge
// column across it.
double WorstEdgeStrip(const Frame &frame, int eye, double shift){
	double worst = 0;
	const double width = kEye[eye].placement.uMax - kEye[eye].placement.uMin;
	const int strip = (int)(std::fabs(shift) / width * kSize) - 2;
	for(int y = 8; y < kSize - 8; y += 4){
		for(int s = 0; s < strip; s += 2){
			const int x = shift > 0 ? s : kSize - 1 - s; // sampling moves left for +shift, right for -shift
			double u, v;
			ViewOfInset(eye, x, y, u, v);
			worst = std::fmax(worst, std::fabs(Px(frame.insetOut[eye], x, y, 0) - IdealRed(eye, u, shift)));
		}
	}
	return worst;
}

std::string Fmt(const char* format, double a, double b = 0, double c = 0){
	char buffer[160];
	snprintf(buffer, sizeof(buffer), format, a, b, c);
	return buffer;
}
std::string Eye(int eye){ return eye == 0 ? "left eye: " : "right eye: "; }

bool AnyLogContains(const char* needle){
	for(const std::string &line : driverLog){
		if(line.find(needle) != std::string::npos){ return true; }
	}
	return false;
}

// colour, pattern and (for a warp) edge behaviour of one eye of a processed frame
void CheckEye(Frame &frame, int eye, double shift, const std::string &scenario){
	const std::string name = scenario + ": " + Eye(eye);
	const Deviation full = FromIdeal(frame.fullOut[eye], eye, false, shift, shift == 0 ? 4 : (int)(0.12 * kSize), kSize - (shift == 0 ? 4 : (int)(0.12 * kSize)));
	const Deviation inset = FromIdeal(frame.insetOut[eye], eye, true, shift, 0, kSize);
	Check(full.red <= 3 && full.green <= 3 && full.blue <= 3, name + "the full view carries colour, pattern and shift " + Fmt("(worst %.1f %.1f %.1f)", full.red, full.green, full.blue));
	Check(inset.green <= 3, name + "colour (green x 0.5) is applied to the inset " + Fmt("(worst %.1f)", inset.green));
	Check(inset.red <= 3 && inset.blue <= 3, name + "the inset pattern lands on its view position, shift included " + Fmt("(worst %.1f %.1f)", inset.red, inset.blue));
	Check(!Within(Px(frame.insetOut[eye], 100, 100, 1), kGreenIn, 8), name + "the inset green changed from its input");
	Check(WorstInsetVsFull(frame, eye) <= 3, name + "inset and full view agree at the same view positions " + Fmt("(worst %.1f)", WorstInsetVsFull(frame, eye)));
	if(shift != 0){
		const double strip = WorstEdgeStrip(frame, eye, shift);
		Check(strip <= 3, name + "no edge smear in the strip the warp pushes off the inset " + Fmt("(worst %.1f)", strip));
	}
}
} // namespace

int main(int argc, char** argv){
	if(argc < 2){
		std::cerr << "usage: LayerWarpTest <resourcesDir> [--no-inset] [--baseline <dir>]\n";
		return 2;
	}
	std::string resources = argv[1];
	std::string baseline;
	bool withInset = true;
	for(int i = 2; i < argc; i++){
		if(strcmp(argv[i], "--no-inset") == 0){ withInset = false; }
		else if(strcmp(argv[i], "--baseline") == 0 && i + 1 < argc){ baseline = argv[++i]; }
	}
	if(!resources.empty() && resources.back() != '\\' && resources.back() != '/'){ resources += "/"; }
	if(!baseline.empty() && baseline.back() != '\\' && baseline.back() != '/'){ baseline += "/"; }

	// the software adapter, found like the driver finds the HMD's
	IDXGIFactory1* factory = nullptr;
	if(FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))){ std::cerr << "no DXGI factory\n"; return 2; }
	IDXGIAdapter1* warp = nullptr;
	for(UINT i = 0; ; i++){
		IDXGIAdapter1* adapter = nullptr;
		if(factory->EnumAdapters1(i, &adapter) != S_OK){ break; }
		DXGI_ADAPTER_DESC1 desc = {};
		adapter->GetDesc1(&desc);
		if(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE){
			adapterLuid = ((uint64_t)(uint32_t)desc.AdapterLuid.HighPart << 32) | (uint64_t)desc.AdapterLuid.LowPart;
			warp = adapter;
			break;
		}
		adapter->Release();
	}
	factory->Release();
	if(!warp){ std::cerr << "no WARP (software) adapter is enumerable on this machine\n"; return 2; }

	MockContext context;
	vr::VRDriverContext() = &context;

	Rig rig;
	if(!MakeRig(rig, warp)){ std::cerr << "cannot create the WARP test device\n"; return 2; }

	driverConfigLoader.info.driverResources = resources;
	FrameProcessor processor;
	auto scenario = [&](const char* name, Kind kind, const FrameProcessSettings &settings, Frame &frame, bool expectOk = true){
		driverLog.clear();
		if(!MakeFrame(rig, kind, frame)){ std::cerr << "cannot create layers for " << name << "\n"; std::exit(2); }
		const bool ok = Run(rig, processor, frame, settings, withInset);
		Check(ok == expectOk, std::string(name) + (expectOk ? ": the frame was processed" : ": the rejected inset is reported as not processed"));
		Check(!frame.fullOut[0].empty() && !frame.insetOut[0].empty(), std::string(name) + ": layers read back");
	};

	// ---- 1. zero warp: colour applied to BOTH layers of BOTH eyes ----
	{
		Frame frame;
		scenario("zero warp", Kind::Separate, MakeSettings(0, 0), frame);
		for(int eye = 0; eye < 2; eye++){ CheckEye(frame, eye, 0, "zero warp"); }
		// seam: the last full-view column left of the placement against the first inset column
		for(int eye = 0; eye < 2; eye++){
			const int seamRow = (int)(0.5 * (kEye[eye].placement.vMin + kEye[eye].placement.vMax) * kSize);
			const int edge = (int)(kEye[eye].placement.uMin * kSize);
			Check(Within(Px(frame.insetOut[eye], 1, (int)(0.5 * kSize), 0), Px(frame.fullOut[eye], edge + 1, seamRow, 0), 3),
				"zero warp: " + Eye(eye) + "seam, inset side matches the full view across the placement edge");
		}
		Check(!AnyLogContains("foveal inset"), "zero warp: no inset note is logged (nothing to report)");
		ReleaseFrame(frame);
	}

	// ---- 2. alignment (a different one per eye): samples leave the inset's texture ----
	{
		Frame frame;
		scenario("alignment", Kind::Separate, MakeSettings(1, 0), frame);
		for(int eye = 0; eye < 2; eye++){ CheckEye(frame, eye, kEye[eye].align, "alignment"); }
		Check(!AnyLogContains("foveal inset"), "alignment: the full-view source was available (no inset note)");
		ReleaseFrame(frame);
	}

	// ---- 3. radial distortion plus a smaller alignment ----
	{
		Frame frame;
		scenario("distortion", Kind::Separate, MakeSettings(0.6, 2.0), frame);
		for(int eye = 0; eye < 2; eye++){
			const double worst = WorstInsetVsFull(frame, eye);
			Check(worst <= 4, "distortion: " + Eye(eye) + "inset and full view agree at the same view positions " + Fmt("(worst %.1f)", worst));
			Check(FromIdeal(frame.insetOut[eye], eye, true, kEye[eye].align * 0.6, 4, kSize - 4).green <= 3, "distortion: " + Eye(eye) + "colour applied to the inset");
		}
		// distortion actually moved something (the pattern is not the identity of the alignment alone)
		double moved = 0;
		for(int y = 8; y < kSize - 8; y += 8){
			for(int x = 8; x < kSize - 8; x += 8){
				double u, v;
				ViewOfInset(0, x, y, u, v);
				moved = std::fmax(moved, std::fabs(Px(frame.insetOut[0], x, y, 0) - IdealRed(0, u, kEye[0].align * 0.6)));
			}
		}
		Check(moved > 4, "distortion: the radial warp is really active in this scenario " + Fmt("(moved %.1f)", moved));
		ReleaseFrame(frame);
	}

	// ---- 4. array layers, one slice per eye, must still work ----
	{
		Frame frame;
		scenario("array", Kind::Array, MakeSettings(1, 0), frame);
		for(int eye = 0; eye < 2; eye++){ CheckEye(frame, eye, kEye[eye].align, "array"); }
		Check(!AnyLogContains("foveal inset"), "array: no inset note is logged");
		ReleaseFrame(frame);
	}

	// ---- 5. one non-array texture for both eyes: the inset is rejected, loudly ----
	{
		Frame frame;
		scenario("shared texture", Kind::SharedFlat, MakeSettings(1, 0), frame, false);
		Check(AnyLogContains("shared by both eyes"), "shared texture: the rejection is logged with its own reason");
		Check(!frame.insetOut[0].empty() && frame.insetOut[0] == frame.insetIn[0], "shared texture: the inset is left untouched, not drawn over by either eye");
		Check(!Within(Px(frame.fullOut[0], 30, 128, 1), kGreenIn, 8), "shared texture: the full view is still processed");
		ReleaseFrame(frame);
	}

	// ---- 6. single-layer output is identical to the pre-change shader ----
	if(!baseline.empty()){
		const FrameProcessSettings settings = MakeSettings(0.8, 0.5, true);
		Frame now, before;
		driverLog.clear();
		if(!MakeFrame(rig, Kind::Separate, now) || !MakeFrame(rig, Kind::Separate, before)){ std::cerr << "cannot create layers\n"; return 2; }
		const bool okNow = Run(rig, processor, now, settings, false);
		driverConfigLoader.info.driverResources = baseline;
		FrameProcessor headProcessor;
		const bool okHead = Run(rig, headProcessor, before, settings, false);
		Check(okNow && okHead, "single layer: both shaders processed the frame");
		Check(!now.fullOut[0].empty() && now.fullOut[0] == before.fullOut[0] && now.fullOut[1] == before.fullOut[1],
			"single layer: output is byte-identical to the pre-change shader (both eyes)");
		// and the processing really happened (the comparison is not of two untouched frames)
		Check(!Within(Px(now.fullOut[0], 128, 128, 1), kGreenIn, 8), "single layer: the compared frame is processed, not passthrough");
		ReleaseFrame(now);
		ReleaseFrame(before);
		driverConfigLoader.info.driverResources = resources;
	}

	if(failures != 0){
		std::cerr << "driver log of the last scenario:\n";
		for(const std::string &line : driverLog){ std::cerr << "  " << line << '\n'; }
	}
	std::cout << "LayerWarp: " << checks << " checks, " << failures << " failures\n";
	return failures == 0 ? 0 : 1;
}
