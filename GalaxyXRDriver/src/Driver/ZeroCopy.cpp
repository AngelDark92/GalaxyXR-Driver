#include "ZeroCopy.h"
#include "DriverLog.h"
#include <chrono>

static double NowSeconds(){
	return std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count() / 1000000.0;
}

ZeroCopyV3& ZeroCopyV3::Get(){
	static ZeroCopyV3 instance;
	return instance;
}

bool ZeroCopyV3::IsProcessingDevice(ID3D11Device* device){
	std::lock_guard<std::mutex> guard(zLock);
	return device != nullptr && device == processingDevice;
}

void ZeroCopyV3::SetProcessingDevice(ID3D11Device* device){
	std::lock_guard<std::mutex> guard(zLock);
	processingDevice = device;
}

// Moves the vrlink-side open out of the map entry so the caller can release
// it after dropping zLock.
void ZeroCopyV3::Released::Add(Opened &opened){
	if(opened.srv){ srvs.push_back(opened.srv); }
	if(opened.resource){ resources.push_back(opened.resource); }
	opened = Opened();
}

void ZeroCopyV3::Released::Run(){
	for(auto *srv : srvs){ srv->Release(); }
	for(auto *resource : resources){ resource->Release(); }
	srvs.clear();
	resources.clear();
}

void ZeroCopyV3::PublishShadow(uint64_t sourceKey, HANDLE sharedHandle){
	Released released;
	bool announce = false;
	size_t known = 0;
	{
		std::lock_guard<std::mutex> guard(zLock);
		auto result = table.Publish(sourceKey, (void*)sharedHandle);
		if(result.replaced){
			// shadow re-registered: drop any vrlink-side open of the old handle
			auto old = openedShadows.find(sourceKey);
			if(old != openedShadows.end()){
				released.Add(old->second);
				openedShadows.erase(old);
			}
		}
		if(result.evicted){
			auto victim = openedShadows.find(result.evictedKey);
			if(victim != openedShadows.end()){
				released.Add(victim->second);
				openedShadows.erase(victim);
			}
		}
		anyEntries.store(table.Size() != 0, std::memory_order_relaxed);
		if(result.registered && !result.replaced && registeredLogged < 8){
			registeredLogged++;
			announce = true;
			known = table.Size();
		}
	}
	released.Run();
	if(announce){
		DriverLog("zero-copy v3: shadow registered for source %llx (%zu tracked)", (unsigned long long)sourceKey, known);
	}
}

void ZeroCopyV3::MarkFresh(uint64_t sourceKey){
	std::lock_guard<std::mutex> guard(zLock);
	table.MarkFresh(sourceKey, NowSeconds());
}

void ZeroCopyV3::Invalidate(uint64_t sourceKey){
	// per submitted layer, also while zero-copy was never used: stay lock-free
	// until the first shadow is registered
	if(!anyEntries.load(std::memory_order_relaxed)){ return; }
	std::lock_guard<std::mutex> guard(zLock);
	table.Invalidate(sourceKey);
}

void ZeroCopyV3::EvictSource(uint64_t sourceKey){
	if(!anyEntries.load(std::memory_order_relaxed)){ return; }
	Released released;
	{
		std::lock_guard<std::mutex> guard(zLock);
		table.Evict(sourceKey);
		auto found = openedShadows.find(sourceKey);
		if(found != openedShadows.end()){
			released.Add(found->second);
			openedShadows.erase(found);
		}
		anyEntries.store(table.Size() != 0, std::memory_order_relaxed);
	}
	released.Run();
}

void ZeroCopyV3::EvictAll(){
	if(!anyEntries.load(std::memory_order_relaxed)){ return; }
	Released released;
	{
		std::lock_guard<std::mutex> guard(zLock);
		table.EvictAll();
		for(auto &pair : openedShadows){
			released.Add(pair.second);
		}
		openedShadows.clear();
		anyEntries.store(false, std::memory_order_relaxed);
	}
	released.Run();
}

ID3D11Resource* ZeroCopyV3::AcquireRedirect(uint64_t sourceKey, ID3D11Device* device){
	if(!Armed() || !device){ return nullptr; }
	void* toOpen = nullptr;
	{
		std::lock_guard<std::mutex> guard(zLock);
		if(device == processingDevice){
			// our own layer->scratch copy shares the staging signature;
			// never redirect our own reads (feedback loop)
			return nullptr;
		}
		switch(table.Find(sourceKey, NowSeconds(), toOpen)){
			case gxr::layers::ShadowTable::Lookup::Hit:
				break;
			case gxr::layers::ShadowTable::Lookup::UnknownKey:
				unknownIdentity++;
				return nullptr;
			case gxr::layers::ShadowTable::Lookup::NoEntry:
				noEntry++;
				return nullptr;
			case gxr::layers::ShadowTable::Lookup::Stale:
				stale++;
				return nullptr;
			case gxr::layers::ShadowTable::Lookup::NoHandle:
			default:
				openFail++;
				return nullptr;
		}
		auto cached = openedShadows.find(sourceKey);
		if(cached != openedShadows.end() && cached->second.resource
				&& cached->second.device == device && cached->second.handle == toOpen){
			// the caller's own reference, taken under the lock: EvictSource
			// may release the cached one the moment the lock is dropped
			cached->second.resource->AddRef();
			return cached->second.resource;
		}
	}
	// open OUTSIDE the lock. ID3D11Device methods are thread safe, and this
	// runs on vrlink's thread which is already mid D3D work on that device.
	ID3D11Resource* opened = nullptr;
	HRESULT hr = device->OpenSharedResource((HANDLE)toOpen, __uuidof(ID3D11Resource), (void**)&opened);
	if(FAILED(hr) || !opened){
		std::lock_guard<std::mutex> guard(zLock);
		openFail++;
		return nullptr;
	}
	Released released;
	ID3D11Resource* result = nullptr;
	{
		std::lock_guard<std::mutex> guard(zLock);
		void* current = nullptr;
		// the shadow may have been re-registered or evicted during the open
		if(table.Find(sourceKey, NowSeconds(), current) == gxr::layers::ShadowTable::Lookup::Hit
				&& current == toOpen){
			Opened &slot = openedShadows[sourceKey];
			released.Add(slot);
			slot.resource = opened;
			slot.device = device;
			slot.handle = toOpen;
			opened->AddRef(); // the caller's reference; the slot keeps its own
			result = opened;
		}
	}
	released.Run();
	if(result){
		return result;
	}
	opened->Release();
	return nullptr;
}

ID3D11ShaderResourceView* ZeroCopyV3::AcquireRedirectSRV(uint64_t sourceKey, ID3D11Device* device){
	// resolve the fresh shadow resource on this device first (handles the
	// device guard, freshness window, lazy open and all bookkeeping)
	// `res` carries the caller reference AcquireRedirect took: it keeps the
	// resource alive for the create below and is dropped on every exit
	ID3D11Resource* res = AcquireRedirect(sourceKey, device);
	if(!res){ return nullptr; }
	{
		std::lock_guard<std::mutex> guard(zLock);
		auto found = openedShadows.find(sourceKey);
		if(found == openedShadows.end() || found->second.resource != res){
			// raced with a refresh; skip this frame (passthrough)
			res->Release();
			return nullptr;
		}
		if(found->second.srv){
			found->second.srv->AddRef(); // caller's reference, taken under the lock
			res->Release();
			return found->second.srv;
		}
	}
	// create OUTSIDE the lock (thread-safe device method). null desc =
	// default view of the whole resource in its own (fully typed) format —
	// the shadow was created with the layer's exact format, so this
	// matches what vrlink's own layer SRV sees.
	ID3D11ShaderResourceView* srv = nullptr;
	if(FAILED(device->CreateShaderResourceView(res, nullptr, &srv)) || !srv){
		{
			std::lock_guard<std::mutex> guard(zLock);
			openFail++;
		}
		res->Release();
		return nullptr;
	}
	ID3D11ShaderResourceView* toRelease = nullptr;
	ID3D11ShaderResourceView* result = nullptr;
	{
		std::lock_guard<std::mutex> guard(zLock);
		auto found = openedShadows.find(sourceKey);
		if(found != openedShadows.end() && found->second.resource == res){
			toRelease = found->second.srv;
			found->second.srv = srv;  // the slot's reference
			srv->AddRef();            // the caller's reference
			result = srv;
		}
	}
	res->Release();
	if(result){
		if(toRelease){ toRelease->Release(); }
		return result;
	}
	srv->Release();
	return nullptr;
}

void ZeroCopyV3::CountRedirect(){
	bool logIt = false;
	uint32_t n = 0;
	{
		std::lock_guard<std::mutex> guard(zLock);
		redirects++;
		n = redirects;
		// first few redirects, then a heartbeat every 1000
		if(redirectsLogged < 3 || (n % 1000) == 0){
			redirectsLogged++;
			logIt = true;
		}
	}
	if(logIt){
		DriverLog("zero-copy v3: redirect active (%u so far) — vrlink is encoding the pre-warped shadow", n);
	}
}

void ZeroCopyV3::CountPassthrough(const char* reason){
	bool logIt = false;
	uint32_t s = 0, ne = 0, ui = 0, of = 0;
	{
		std::lock_guard<std::mutex> guard(zLock);
		if(passLogged < 6){
			passLogged++;
			logIt = true;
			s = stale; ne = noEntry; ui = unknownIdentity; of = openFail;
		}
	}
	if(logIt){
		DriverLog("zero-copy v3: passthrough (%s) — unprocessed frame shipped (stale=%u noEntry=%u unknownIdentity=%u openFail=%u)",
			reason, s, ne, ui, of);
	}
}

void ZeroCopyV3::MaybeHeartbeat(){
	if(!Armed()){ return; }
	bool logIt = false;
	uint32_t r = 0, s = 0, ne = 0, ui = 0, of = 0, nm = 0;
	{
		std::lock_guard<std::mutex> guard(zLock);
		double now = NowSeconds();
		if(now - lastHeartbeat >= 30.0){
			lastHeartbeat = now;
			logIt = true;
			r = redirects; s = stale; ne = noEntry; ui = unknownIdentity; of = openFail; nm = nearMissLogged;
		}
	}
	if(logIt){
		DriverLog("zero-copy v3: heartbeat — redirects=%u stale=%u noEntry=%u unknownIdentity=%u openFail=%u nearMiss=%u (all-zero counters while armed mean the staging copy is NOT reaching the hook)",
			r, s, ne, ui, of, nm);
	}
}

void ZeroCopyV3::NearMiss(const char* detail){
	bool logIt = false;
	{
		std::lock_guard<std::mutex> guard(zLock);
		if(nearMissLogged < 8){
			nearMissLogged++;
			logIt = true;
		}
	}
	if(logIt){
		DriverLog("zero-copy v3: near-miss (%s) — a staging-like copy was NOT redirected for this reason", detail);
	}
}
