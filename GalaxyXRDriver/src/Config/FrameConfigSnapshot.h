#pragma once
// 2026-11-29 present-path lock fix.
//
// The frame path (DirectModeComponentShim SubmitLayer / Present) used to take
// driverConfigLock to read driverConfig. GalaxyXRDeviceProvider::RunFrame
// holds that same lock for its whole body (~0.4 ms per call at ~95 Hz), so
// the Present thread regularly waited for RunFrame before forwarding the
// frame to vrlink. In a live stall capture every stalled vrlink Present was
// preceded by exactly such a wait.
//
// Instead, every writer of the frame-relevant config publishes an immutable
// snapshot while it holds driverConfigLock, and the frame path reads the
// latest snapshot lock-free.
//
// Writers (all already hold driverConfigLock when they publish):
//   - ConfigLoader::ParseConfig commit       (whole driverConfig replaced)
//   - ConfigLoader::ReadInfo                  (info.isDashboardOpen)
//   - GalaxyXRDeviceProvider::RunFrame        (dashboard events -> info)
//   - GalaxyXRDeviceProvider::Init            (first publish)
// Readers: DirectModeComponentShim frame-path helpers.
//
// Header-only on purpose: unit-test fixtures compile driver .cpp files
// directly and must not need a new translation unit.
#include "Config.h"
#include "SdrColorPolicy.h"
#include "ConfigLoader.h"
#include <atomic>
#include <memory>

struct FrameConfigSnapshot{
	StreamFrameConfig streamFrame = {};
	ControllersConfig controllers = {};
	gxr::Sdr10BaselinePolicy policy = {};
	uint64_t debugGeneration = 0;
	bool isDashboardOpen = false;
	// driverConfigCommitGeneration at publish time (diagnostics only)
	uint64_t commitGeneration = 0;
};

namespace gxr{
namespace frameconfig{

inline std::shared_ptr<const FrameConfigSnapshot>& Slot(){
	static std::shared_ptr<const FrameConfigSnapshot> slot;
	return slot;
}

// Bumped by every publish; lets readers skip work when nothing changed.
inline std::atomic<uint64_t>& PublishGeneration(){
	static std::atomic<uint64_t> generation{0};
	return generation;
}

// REQUIRES driverConfigLock held by the caller (all callers already hold it).
// Builds the snapshot from the same driverConfig state the frame path used to
// read under the lock, so the values are identical, only the read is moved.
inline void PublishLocked(){
	auto snap = std::make_shared<FrameConfigSnapshot>();
	snap->streamFrame = driverConfig.streamFrame;
	snap->controllers = driverConfig.controllers;
	snap->policy = gxr::ResolveSdr10Policy(driverConfig);
	snap->debugGeneration = driverConfig.debugGeneration;
	snap->isDashboardOpen = driverConfigLoader.info.isDashboardOpen;
	snap->commitGeneration = PublishGeneration().load(std::memory_order_relaxed) + 1;
	std::shared_ptr<const FrameConfigSnapshot> published = std::move(snap);
	// C++17 atomic shared_ptr free functions: the internal spin lock is held
	// only for the pointer swap (nanoseconds), never across RunFrame's work.
	std::atomic_store_explicit(&Slot(), published, std::memory_order_release);
	PublishGeneration().fetch_add(1, std::memory_order_acq_rel);
}

// Lock-free for the caller (never waits on driverConfigLock). Returns null
// only before the first publish (driver Init), when the frame path is not
// running yet; callers fall back to the locked read in that case.
inline std::shared_ptr<const FrameConfigSnapshot> Load(){
	return std::atomic_load_explicit(&Slot(), std::memory_order_acquire);
}

}
}
