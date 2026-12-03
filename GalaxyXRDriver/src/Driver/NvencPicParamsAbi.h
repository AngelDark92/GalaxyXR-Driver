#pragma once
// NV_ENC_PIC_PARAMS 11.1 -> 12.1 translation table.
//
// vrlink opens its NVENC session at API 11.1, so the only picture fields it can
// ever set are those of the 11.1 struct (3344 bytes). The tap upgrades the
// session to 12.1 (3360 bytes), where the layout moved: the codec union grew
// by 16 bytes (AV1), shifting everything after it. Every 11.1 byte therefore
// has exactly one of these fates, listed here once and used by both the
// runtime copy (NvencTap.cpp) and tests/nvenc-abi/NvencAbiTest.cpp:
//
//   Copy        carried to its 12.1 slot
//   Rewritten   the version word, set by the caller of Translate
//   Padding     compiler padding, never read
//   Reserved    11.1 "must be zero" bytes; 12.1 may define a field there
//               (timeCode, ...). Not copied; nonzero is reported.
//   Untranslated  codec union content that has no field-for-field 12.1 slot
//               for this (caller layout, session codec) pair. Not copied;
//               nonzero is reported.
//
// Offsets are measured from the real headers (nvEncodeAPI11.h / nvEncodeAPI12.h,
// vendored in tests/nvenc-abi/) by the ABI test, never taken from the vendored
// 13.1 header. Pure data: no NVENC header is needed to include this file.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace NvencPicAbi {

// the tap's codec numbering (0 HEVC / 1 H264 / 2 AV1; -1 unknown)
constexpr int kCodecHevc = 0, kCodecH264 = 1, kCodecAv1 = 2, kCodecUnknown = -1;

constexpr size_t kSize11 = 3344;          // sizeof(NV_ENC_PIC_PARAMS), 11.1
constexpr size_t kSize12 = 3360;          // sizeof(NV_ENC_PIC_PARAMS), 12.1
constexpr size_t kCodecUnionOffset = 80;  // codecPicParams, both eras
constexpr size_t kCodecUnionSize11 = 1536;

enum class Action : uint8_t { Copy, Rewritten, Padding, Reserved, Untranslated };

struct Span {
	const char* name;   // member name in the 11.1 header; "<padding>" for padding
	uint16_t off11;     // byte offset in the 11.1 struct (codec rows: from the union start)
	uint16_t size;
	uint16_t off12;     // destination offset in the 12.1 struct (Copy only)
	Action action;
	bool bitWord;       // name is the first bitfield member of a 32-bit word
	bool meHint = false; // external ME hint field (16x16-block hints: no AV1 form, see DropsMeHints)
};

// bytes [0, 80) of NV_ENC_PIC_PARAMS
constexpr Span kRowsHead[] = {
	{ "version",           0,  4,  0, Action::Rewritten, false },
	{ "inputWidth",        4,  4,  4, Action::Copy, false },
	{ "inputHeight",       8,  4,  8, Action::Copy, false },
	{ "inputPitch",       12,  4, 12, Action::Copy, false },
	{ "encodePicFlags",   16,  4, 16, Action::Copy, false },
	{ "frameIdx",         20,  4, 20, Action::Copy, false },
	{ "inputTimeStamp",   24,  8, 24, Action::Copy, false },
	{ "inputDuration",    32,  8, 32, Action::Copy, false },
	{ "inputBuffer",      40,  8, 40, Action::Copy, false },
	{ "outputBitstream",  48,  8, 48, Action::Copy, false },
	{ "completionEvent",  56,  8, 56, Action::Copy, false },
	{ "bufferFmt",        64,  4, 64, Action::Copy, false },
	{ "pictureStruct",    68,  4, 68, Action::Copy, false },
	{ "pictureType",      72,  4, 72, Action::Copy, false },
	{ "<padding>",        76,  4,  0, Action::Padding, false },
};

// bytes [1616, 3344) of NV_ENC_PIC_PARAMS (everything after codecPicParams)
constexpr Span kRowsTail[] = {
	{ "meHintCountsPerBlock", 1616,   32, 1632, Action::Copy, false, true },
	{ "meExternalHints",      1648,    8, 1664, Action::Copy, false, true },
	{ "reserved1",            1656,   24,    0, Action::Reserved, false },
	{ "reserved2",            1680,   16,    0, Action::Reserved, false },
	{ "qpDeltaMap",           1696,    8, 1712, Action::Copy, false },
	{ "qpDeltaMapSize",       1704,    4, 1720, Action::Copy, false },
	{ "reservedBitFields",    1708,    4,    0, Action::Reserved, false },
	{ "meHintRefPicDist",     1712,    4, 1728, Action::Copy, false, true },
	{ "<padding>",            1716,    4,    0, Action::Padding, false },
	{ "alphaBuffer",          1720,    8, 1736, Action::Copy, false },
	{ "reserved3",            1728, 1144,    0, Action::Reserved, false },
	{ "reserved4",            2872,  472,    0, Action::Reserved, false },
};

// codecPicParams content, offsets relative to the union start (same in both
// eras). Selected by (caller layout, session codec). The sub-structs below are
// the 11.1 definitions; 12.1 keeps every named member at the same offset and
// carves NV_ENC_TIME_CODE (28 bytes) out of the 11.1 reserved area.
constexpr Span kRowsH264[] = {   // NV_ENC_PIC_PARAMS_H264
	{ "displayPOCSyntax",                0,    4,    0, Action::Copy, false },
	{ "reserved3",                       4,    4,    0, Action::Reserved, false },
	{ "refPicFlag",                      8,    4,    8, Action::Copy, false },
	{ "colourPlaneId",                  12,    4,   12, Action::Copy, false },
	{ "forceIntraRefreshWithFrameCnt",  16,    4,   16, Action::Copy, false },
	{ "constrainedFrame",               20,    4,   20, Action::Copy, true },
	{ "sliceTypeData",                  24,    8,   24, Action::Copy, false },
	{ "sliceTypeArrayCnt",              32,    4,   32, Action::Copy, false },
	{ "seiPayloadArrayCnt",             36,    4,   36, Action::Copy, false },
	{ "seiPayloadArray",                40,    8,   40, Action::Copy, false },
	{ "sliceMode",                      48,    4,   48, Action::Copy, false },
	{ "sliceModeData",                  52,    4,   52, Action::Copy, false },
	{ "ltrMarkFrameIdx",                56,    4,   56, Action::Copy, false },
	{ "ltrUseFrameBitmap",              60,    4,   60, Action::Copy, false },
	{ "ltrUsageMode",                   64,    4,   64, Action::Copy, false },
	{ "forceIntraSliceCount",           68,    4,   68, Action::Copy, false },
	{ "forceIntraSliceIdx",             72,    8,   72, Action::Copy, false },
	{ "h264ExtPicParams",               80,  128,   80, Action::Copy, false },
	{ "reserved",                      208,  840,    0, Action::Reserved, false },
	{ "reserved2",                    1048,  488,    0, Action::Reserved, false },
};
constexpr Span kRowsHevc[] = {   // NV_ENC_PIC_PARAMS_HEVC
	{ "displayPOCSyntax",                0,    4,    0, Action::Copy, false },
	{ "refPicFlag",                      4,    4,    4, Action::Copy, false },
	{ "temporalId",                      8,    4,    8, Action::Copy, false },
	{ "forceIntraRefreshWithFrameCnt",  12,    4,   12, Action::Copy, false },
	{ "constrainedFrame",               16,    4,   16, Action::Copy, true },
	{ "<padding>",                      20,    4,    0, Action::Padding, false },
	{ "sliceTypeData",                  24,    8,   24, Action::Copy, false },
	{ "sliceTypeArrayCnt",              32,    4,   32, Action::Copy, false },
	{ "sliceMode",                      36,    4,   36, Action::Copy, false },
	{ "sliceModeData",                  40,    4,   40, Action::Copy, false },
	{ "ltrMarkFrameIdx",                44,    4,   44, Action::Copy, false },
	{ "ltrUseFrameBitmap",              48,    4,   48, Action::Copy, false },
	{ "ltrUsageMode",                   52,    4,   52, Action::Copy, false },
	{ "seiPayloadArrayCnt",             56,    4,   56, Action::Copy, false },
	{ "reserved",                       60,    4,    0, Action::Reserved, false },
	{ "seiPayloadArray",                64,    8,   64, Action::Copy, false },
	{ "reserved2",                      72,  976,    0, Action::Reserved, false },
	{ "reserved3",                    1048,  488,    0, Action::Reserved, false },
};
// 11.1 has no AV1 picture params, so an AV1 session is only ever reached by a
// codec override on an HEVC caller (and an H264-layout caller on a different
// codec is not a supported pairing): the union has no field-for-field mapping.
constexpr Span kRowsUntranslated[] = {
	{ "codecPicParams", 0, 1536, 0, Action::Untranslated, false },
};

struct Table { const Span* spans; size_t count; };
inline Table CodecTable(int callerLayout, int sessionCodec){
	if(callerLayout == kCodecHevc && sessionCodec == kCodecHevc){ return { kRowsHevc, sizeof(kRowsHevc) / sizeof(Span) }; }
	if(callerLayout == kCodecH264 && sessionCodec == kCodecH264){ return { kRowsH264, sizeof(kRowsH264) / sizeof(Span) }; }
	return { kRowsUntranslated, sizeof(kRowsUntranslated) / sizeof(Span) };
}

// NV_ENC_INITIALIZE_PARAMS is retagged in place. The 32-bit flags word after
// enablePTD (byte 68) has the same bits 0..4 in both eras; 12.1 inserts
// splitEncodeMode:4 at bit 5, so any 11.1 bit >= 5 reaches the driver as a
// different feature. NvencTap.cpp refuses such a request.
constexpr size_t kInitFlagsWordOffset = 68;
constexpr uint32_t kInitFlagsSharedBits = 5;

// -------- compile-time self checks: every table tiles its range exactly --------
// rows must follow each other without gap or overlap from `start` to `end`
template<size_t N> constexpr bool Tiles(const Span (&t)[N], size_t start, size_t end){
	size_t at = start;
	for(size_t i = 0; i < N; i++){
		if(t[i].off11 != at){ return false; }
		at += t[i].size;
	}
	return at == end;
}
static_assert(Tiles(kRowsHead, 0, kCodecUnionOffset), "NV_ENC_PIC_PARAMS head table does not tile [0, 80)");
static_assert(Tiles(kRowsH264, 0, kCodecUnionSize11), "H264 pic params table does not tile the 1536-byte union");
static_assert(Tiles(kRowsHevc, 0, kCodecUnionSize11), "HEVC pic params table does not tile the 1536-byte union");
static_assert(Tiles(kRowsUntranslated, 0, kCodecUnionSize11), "untranslated union table does not tile the 1536-byte union");
static_assert(Tiles(kRowsTail, kCodecUnionOffset + kCodecUnionSize11, kSize11), "NV_ENC_PIC_PARAMS tail table does not tile [1616, 3344)");

constexpr bool Same(const char* a, const char* b){
	while(*a && *a == *b){ a++; b++; }
	return *a == *b;
}
template<size_t N> constexpr size_t Off11Of(const Span (&t)[N], const char* name){
	for(size_t i = 0; i < N; i++){ if(Same(t[i].name, name)){ return t[i].off11; } }
	return (size_t)-1;
}
template<size_t N> constexpr size_t Off12Of(const Span (&t)[N], const char* name){
	for(size_t i = 0; i < N; i++){ if(Same(t[i].name, name)){ return t[i].off12; } }
	return (size_t)-1;
}
// the caller's qpDeltaMap slot (11.1) and the one the driver reads (12.1)
constexpr size_t kQpDeltaMap11Offset = Off11Of(kRowsTail, "qpDeltaMap");
constexpr size_t kQpDeltaMapSize11Offset = Off11Of(kRowsTail, "qpDeltaMapSize");
constexpr size_t kQpDeltaMap12Offset = Off12Of(kRowsTail, "qpDeltaMap");
constexpr size_t kQpDeltaMapSize12Offset = Off12Of(kRowsTail, "qpDeltaMapSize");
static_assert(kQpDeltaMap11Offset == 1696 && kQpDeltaMapSize11Offset == 1704 && kQpDeltaMap12Offset == 1712 && kQpDeltaMapSize12Offset == 1720,
	"qpDeltaMap slots moved");

// 12.1 slots of the three ME hint fields, for a caller struct that is already
// 12.1 (a session the caller opened itself at 12.x; no translation happens).
constexpr size_t kMeHintCounts12Offset = Off12Of(kRowsTail, "meHintCountsPerBlock");
constexpr size_t kMeHintCounts12Size = 32;
constexpr size_t kMeExternalHints12Offset = Off12Of(kRowsTail, "meExternalHints");
constexpr size_t kMeHintRefPicDist12Offset = Off12Of(kRowsTail, "meHintRefPicDist");
static_assert(kMeHintCounts12Offset == 1632 && kMeExternalHints12Offset == 1664 && kMeHintRefPicDist12Offset == 1728, "ME hint slots moved");

// One 11.1 region that carried nonzero bytes the 12.1 session cannot receive.
struct Hazard {
	const Span* span;   // the table row (codec rows: offsets are union-relative)
	size_t offset11;    // absolute 11.1 offset of the row start
	size_t firstNonzero; // absolute 11.1 offset of the first nonzero byte
	bool codecRow;
};
constexpr size_t kMaxHazards = 32;

inline bool AllZero(const unsigned char* p, size_t n, size_t* firstNonzero){
	for(size_t i = 0; i < n; i++){ if(p[i]){ *firstNonzero = i; return false; } }
	return true;
}

// The tap's AV1 codec override turns vrlink's HEVC/H264 session into AV1.
// vrlink's external ME hints are 16x16-block hints (NVENC_EXTERNAL_ME_HINT);
// AV1 takes superblock hints (NVENC_EXTERNAL_ME_SB_HINT), so they have no form
// there and are not forwarded. Session codec AV1 can only be reached through
// that override: 11.1 has no AV1 picture params.
inline bool DropsMeHints(int callerLayout, int sessionCodec){
	return sessionCodec == kCodecAv1 && callerLayout != kCodecAv1;
}

inline void Apply(const Span* spans, size_t count, size_t base, bool codecRow, bool dropMeHints, const unsigned char* caller, unsigned char* out, Hazard* hazards, size_t* nHazards){
	for(size_t i = 0; i < count; i++){
		const Span& s = spans[i];
		const bool notForwarded = s.action == Action::Copy && s.meHint && dropMeHints;
		if(s.action == Action::Copy && !notForwarded){
			memcpy(out + base + s.off12, caller + base + s.off11, s.size);
		}else if(notForwarded || s.action == Action::Reserved || s.action == Action::Untranslated){
			size_t first = 0;
			if(!AllZero(caller + base + s.off11, s.size, &first) && *nHazards < kMaxHazards){
				hazards[(*nHazards)++] = { &s, base + s.off11, base + s.off11 + first, codecRow };
			}
		}
	}
}

// Translate an 11.1 NV_ENC_PIC_PARAMS (caller, >= kSize11 bytes) into a 12.1
// one (out, >= kSize12 bytes; zeroed here). The version word is left to the
// caller. callerLayout is the codec vrlink's own struct was built for (its
// requested codec), sessionCodec the codec the session really runs.
// Returns the number of hazards written to `hazards` (capacity kMaxHazards).
inline size_t Translate(const unsigned char* caller, unsigned char* out, int callerLayout, int sessionCodec, Hazard* hazards){
	memset(out, 0, kSize12);
	size_t n = 0;
	const bool dropMe = DropsMeHints(callerLayout, sessionCodec);
	Apply(kRowsHead, sizeof(kRowsHead) / sizeof(Span), 0, false, dropMe, caller, out, hazards, &n);
	const Table codec = CodecTable(callerLayout, sessionCodec);
	Apply(codec.spans, codec.count, kCodecUnionOffset, true, dropMe, caller, out, hazards, &n);
	Apply(kRowsTail, sizeof(kRowsTail) / sizeof(Span), 0, false, dropMe, caller, out, hazards, &n);
	return n;
}

} // namespace NvencPicAbi
