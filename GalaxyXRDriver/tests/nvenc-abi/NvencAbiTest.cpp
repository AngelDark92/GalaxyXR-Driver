// NVENC 11.1 -> 12.1 ABI test.
//
// vrlink opens its session at 11.1; the tap upgrades it to 12.1. This test
// compiles the REAL 11.1 and 12.1 headers (AbiProbe.cpp, one TU per era) and
// checks, from measured offsets only:
//   A. every struct the tap passes through with a version retag keeps each of
//      its 11.1 members in place in 12.1, 12.1 additions only overlay 11.1
//      reserved space, and every remaining difference is an explicit, explained
//      entry below (anything else fails the test);
//   B. the NV_ENC_PIC_PARAMS translation table used at runtime
//      (NvencPicParamsAbi.h) matches both headers field by field and accounts
//      for every byte of the 11.1 struct;
//   C. the runtime translation function moves, reports and zeroes exactly what
//      the table says, including the #42 fields (external ME hints).
#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "AbiRecord.h"
#include "NvencPicParamsAbi.h"

namespace {
int checks = 0, failures = 0;
void Check(bool ok, const char* fmt, ...){
	checks++;
	if(ok){ return; }
	failures++;
	va_list args; va_start(args, fmt);
	printf("FAIL: "); vprintf(fmt, args); printf("\n");
	va_end(args);
}

struct Layout {
	std::vector<AbiRecord> all;
	std::map<std::string, AbiRecord> byKey;
	std::vector<std::string> structs;                       // in header order
	const AbiRecord* Find(const std::string& s, const std::string& m) const {
		const auto it = byKey.find(s + "." + m);
		return it == byKey.end() ? nullptr : &it->second;
	}
};
Layout Load(size_t(*emit)(AbiRecord*, size_t)){
	Layout l;
	l.all.resize(emit(nullptr, 0));
	emit(l.all.data(), l.all.size());
	for(const AbiRecord& r : l.all){
		l.byKey[std::string(r.strct) + "." + r.member] = r;
		if(r.kind == AbiKind::Struct){ l.structs.push_back(r.strct); }
	}
	return l;
}
// bit range of a record inside its struct
void BitRange(const AbiRecord& r, size_t* b0, size_t* b1){
	if(r.kind == AbiKind::Bits){ *b0 = r.offset; *b1 = r.offset + r.size; }
	else{ *b0 = r.offset * 8; *b1 = (r.offset + r.size) * 8; }
}
bool IsReserved(const char* member){ return !strncmp(member, "reserved", 8); }
bool IsUnion(const std::string& s){ return s == "NV_ENC_CODEC_PIC_PARAMS" || s == "NV_ENC_CODEC_CONFIG" || s == "NV_ENC_PIC_PARAMS_H264_EXT"; }

struct Known { const char* key; const char* reason; };

// ---- explained differences between the 11.1 and 12.1 layouts ----
// key: "STRUCT.member" (a member or a struct size when member is empty)
const char* kD3D12 = "D3D12 interop only: vrlink streams D3D11 textures, the tap's post-pack path is D3D11; a D3D12 registration is NOT adapted";
const char* kLockStats = "[out] rate-control statistics moved 140 -> 92 in 12.1; only meaningful with getRCStats, which vrlink does not request; copied back at 11.1 offsets, not translated";
const Known kKnown[] = {
	{ "NV_ENC_INITIALIZE_PARAMS.enableOutputInVidmem", "12.1 inserts splitEncodeMode:4 at flags bit 5 (11.1 enableOutputInVidmem); refused at runtime by InitFlagsHazard" },
	{ "NV_ENC_CODEC_PIC_PARAMS.", "12.1 union grew by the AV1 member (1536 -> 1552); translated by the NvencPicAbi tables" },
	{ "NV_ENC_LOCK_BITSTREAM.", "12.1 struct is 8 bytes larger; the tap calls on a scratch copy and returns the 11.1 extent" },
	{ "NV_ENC_LOCK_BITSTREAM.intraMBCount", kLockStats },
	{ "NV_ENC_LOCK_BITSTREAM.interMBCount", kLockStats },
	{ "NV_ENC_LOCK_BITSTREAM.averageMVX", kLockStats },
	{ "NV_ENC_LOCK_BITSTREAM.averageMVY", kLockStats },
	{ "NV_ENC_LOCK_BITSTREAM.alphaLayerSizeInBytes", kLockStats },
	{ "NV_ENC_REGISTER_RESOURCE.pOutputFencePoint", kD3D12 },
	{ "NV_ENC_INPUT_RESOURCE_D3D12.pInputBuffer", kD3D12 },
	{ "NV_ENC_INPUT_RESOURCE_D3D12.inputFencePoint", kD3D12 },
	{ "NV_ENC_OUTPUT_RESOURCE_D3D12.pOutputBuffer", kD3D12 },
	{ "NV_ENC_OUTPUT_RESOURCE_D3D12.outputFencePoint", kD3D12 },
	{ "NV_ENC_INPUT_RESOURCE_D3D12.", kD3D12 },
	{ "NV_ENC_OUTPUT_RESOURCE_D3D12.", kD3D12 },
	{ "NV_ENC_FENCE_POINT_D3D12.", kD3D12 },
	{ "NV_ENC_FENCE_POINT_D3D12.pFence", kD3D12 },
	{ "NV_ENC_FENCE_POINT_D3D12.value", kD3D12 },
};
// 12.1 members that overlay a NAMED (not reserved) 11.1 member
const Known kKnownOverlay[] = {
	{ "NV_ENC_INITIALIZE_PARAMS.splitEncodeMode", "overlays 11.1 enableOutputInVidmem (flags bit 5); refused at runtime by InitFlagsHazard" },
	{ "NV_ENC_FENCE_POINT_D3D12.version", kD3D12 },
	{ "NV_ENC_FENCE_POINT_D3D12.pFence", kD3D12 },
	{ "NV_ENC_REGISTER_RESOURCE.chromaOffset", kD3D12 },  // overlays 11.1 pOutputFencePoint
	{ "NV_ENC_INPUT_RESOURCE_D3D12.version", kD3D12 },
	{ "NV_ENC_OUTPUT_RESOURCE_D3D12.version", kD3D12 },
};
const Known* FindKnown(const Known* list, size_t n, const std::string& key){
	for(size_t i = 0; i < n; i++){ if(key == list[i].key){ return &list[i]; } }
	return nullptr;
}
bool SkipStruct(const std::string& s){
	// handled by the translation table (B) instead of by position
	return s == "NV_ENC_PIC_PARAMS";
}
bool D3D12Struct(const std::string& s){ return s == "NV_ENC_FENCE_POINT_D3D12" || s == "NV_ENC_INPUT_RESOURCE_D3D12" || s == "NV_ENC_OUTPUT_RESOURCE_D3D12"; }

// ------------------------------- A -------------------------------
void CheckRetaggedStructs(const Layout& a, const Layout& b){
	printf("== A. structs passed through with a version retag: 11.1 vs 12.1 ==\n");
	size_t exact = 0, reserved = 0, known = 0;
	std::vector<std::string> knownLines;
	for(const std::string& s : a.structs){
		if(SkipStruct(s)){ continue; }
		for(const AbiRecord& r : a.all){
			if(s != r.strct){ continue; }
			const std::string key = std::string(r.strct) + "." + r.member;
			const AbiRecord* o = b.Find(r.strct, r.member);
			const bool same = o && o->kind == r.kind && o->offset == r.offset && o->size == r.size;
			if(same){ exact++; continue; }
			const Known* k = FindKnown(kKnown, sizeof(kKnown) / sizeof(Known), key);
			if(k){
				known++;
				char line[400];
				if(o){ snprintf(line, sizeof line, "  known  %s: 11.1 (%zu,%zu) 12.1 (%zu,%zu) - %s", key.c_str(), r.offset, r.size, o->offset, o->size, k->reason); }
				else{ snprintf(line, sizeof line, "  known  %s: 11.1 (%zu,%zu) absent in 12.1 - %s", key.c_str(), r.offset, r.size, k->reason); }
				knownLines.push_back(line);
				continue;
			}
			if(r.kind != AbiKind::Struct && IsReserved(r.member)){ reserved++; continue; }
			if(o){ Check(false, "%s changed between 11.1 (%zu,%zu) and 12.1 (%zu,%zu) and is not an explained difference (REGRESSION RISK)", key.c_str(), r.offset, r.size, o->offset, o->size); }
			else{ Check(false, "%s exists in 11.1 but not in 12.1 (REGRESSION RISK)", key.c_str()); }
		}
		// 12.1 additions must lie inside 11.1 reserved space
		if(IsUnion(s) || D3D12Struct(s)){ continue; }
		std::vector<std::pair<size_t, size_t>> reservedRanges, namedRanges;
		for(const AbiRecord& r : a.all){
			if(s != r.strct || r.kind == AbiKind::Struct){ continue; }
			size_t b0, b1; BitRange(r, &b0, &b1);
			(IsReserved(r.member) ? reservedRanges : namedRanges).push_back({ b0, b1 });
		}
		for(const AbiRecord& r : b.all){
			if(s != r.strct || r.kind == AbiKind::Struct || a.Find(r.strct, r.member) || IsReserved(r.member)){ continue; }
			size_t b0, b1; BitRange(r, &b0, &b1);
			const std::string key = std::string(r.strct) + "." + r.member;
			bool inReserved = false, overNamed = false;
			for(auto& rr : reservedRanges){ if(b0 >= rr.first && b1 <= rr.second){ inReserved = true; } }
			for(auto& nr : namedRanges){ if(b0 < nr.second && b1 > nr.first){ overNamed = true; } }
			if(overNamed){
				const Known* k = FindKnown(kKnownOverlay, sizeof(kKnownOverlay) / sizeof(Known), key);
				if(k){ known++; char line[300]; snprintf(line, sizeof line, "  known  12.1 member %s overlays a named 11.1 member - %s", key.c_str(), k->reason); knownLines.push_back(line); }
				else{ Check(false, "12.1 member %s overlays a named 11.1 member (REGRESSION RISK)", key.c_str()); }
			}else{
				Check(inReserved, "12.1 member %s lies outside 11.1 reserved space and outside every 11.1 member", key.c_str());
			}
		}
	}
	for(const std::string& l : knownLines){ printf("%s\n", l.c_str()); }
	printf("  %zu members identical, %zu reserved members moved/narrowed (11.1 contract: zero), %zu explained differences\n", exact, reserved, known);

	// the tap refuses 11.1 flag bits >= kInitFlagsSharedBits; they must be exactly the ones that differ
	const size_t flagBase = NvencPicAbi::kInitFlagsWordOffset * 8;
	for(const AbiRecord& r : a.all){
		if(strcmp(r.strct, "NV_ENC_INITIALIZE_PARAMS") || r.kind != AbiKind::Bits || IsReserved(r.member)){ continue; }
		const AbiRecord* o = b.Find(r.strct, r.member);
		const bool shared = r.offset < flagBase + NvencPicAbi::kInitFlagsSharedBits;
		Check(o && ((o->offset == r.offset && o->size == r.size) == shared), "InitFlagsHazard threshold: %s (11.1 bit %zu) must match 12.1 exactly when below bit %u and differ above",
			r.member, r.offset - flagBase, NvencPicAbi::kInitFlagsSharedBits);
	}
	const AbiRecord* ptd = a.Find("NV_ENC_INITIALIZE_PARAMS", "enablePTD");
	Check(ptd && ptd->offset + 4 == NvencPicAbi::kInitFlagsWordOffset, "flags word offset is enablePTD + 4");
}

// ------------------------------- B -------------------------------
struct Scope { const char* strct; const NvencPicAbi::Span* spans; size_t count; const char* label; };

void CheckScopeAgainstHeaders(const Layout& a, const Layout& b, const Scope& sc){
	for(size_t i = 0; i < sc.count; i++){
		const NvencPicAbi::Span& s = sc.spans[i];
		using NvencPicAbi::Action;
		if(s.action == Action::Padding){
			for(const AbiRecord& r : a.all){
				if(strcmp(r.strct, sc.strct) || r.kind == AbiKind::Struct){ continue; }
				size_t b0, b1; BitRange(r, &b0, &b1);
				Check(!(b0 < (size_t)(s.off11 + s.size) * 8 && b1 > (size_t)s.off11 * 8), "%s %s: padding row [%u,%u) overlaps 11.1 member %s", sc.label, s.name, s.off11, s.off11 + s.size, r.member);
			}
			continue;
		}
		if(s.action == Action::Untranslated){
			const AbiRecord* u = a.Find("NV_ENC_PIC_PARAMS", "codecPicParams");
			Check(u && u->size == s.size, "%s: untranslated union row size %u vs 11.1 codecPicParams %zu", sc.label, s.size, u ? u->size : 0);
			continue;
		}
		if(s.bitWord){
			const AbiRecord* r11 = a.Find(sc.strct, s.name);
			const AbiRecord* r12 = b.Find(sc.strct, s.name);
			Check(r11 && r11->kind == AbiKind::Bits && r11->offset / 32 == s.off11 / 4 && s.size == 4, "%s %s: bit word row does not match 11.1", sc.label, s.name);
			Check(r12 && r12->kind == AbiKind::Bits && r12->offset / 32 == s.off12 / 4, "%s %s: bit word destination does not match 12.1", sc.label, s.name);
			// every bit member of the word keeps its position relative to the word
			for(const AbiRecord& r : a.all){
				if(strcmp(r.strct, sc.strct) || r.kind != AbiKind::Bits || r.offset / 32 != s.off11 / 4){ continue; }
				const AbiRecord* o = b.Find(r.strct, r.member);
				Check(o && o->size == r.size && o->offset - (size_t)s.off12 * 8 == r.offset - (size_t)s.off11 * 8, "%s bit member %s moves relative to its word", sc.label, r.member);
			}
			continue;
		}
		const AbiRecord* r11 = a.Find(sc.strct, s.name);
		Check(r11 && r11->kind == AbiKind::Field && r11->offset == s.off11 && r11->size == s.size,
			"%s %s: table (%u,%u) vs 11.1 header (%zu,%zu)", sc.label, s.name, s.off11, s.size, r11 ? r11->offset : 0, r11 ? r11->size : 0);
		if(s.action == Action::Copy){
			const AbiRecord* r12 = b.Find(sc.strct, s.name);
			Check(r12 && r12->kind == AbiKind::Field && r12->offset == s.off12 && r12->size == s.size,
				"%s %s: table destination (%u,%u) vs 12.1 header (%zu,%zu)", sc.label, s.name, s.off12, s.size, r12 ? r12->offset : 0, r12 ? r12->size : 0);
		}
	}
}

// every 11.1 member of the struct (other than the codec union itself) is in one of the tables
void CheckNameCoverage(const Layout& a, const char* strct, std::vector<Scope> scopes){
	for(const AbiRecord& r : a.all){
		if(strcmp(r.strct, strct) || r.kind == AbiKind::Struct || !strcmp(r.member, "codecPicParams")){ continue; }
		bool found = false;
		for(const Scope& sc : scopes){
			for(size_t i = 0; i < sc.count; i++){
				const NvencPicAbi::Span& s = sc.spans[i];
				if(r.kind == AbiKind::Bits){ if(s.bitWord && r.offset / 32 == s.off11 / 4){ found = true; } }
				else if(!strcmp(s.name, r.member)){ found = true; }
			}
		}
		Check(found, "%s.%s is not accounted for in the translation table", strct, r.member);
	}
}

void Dump(const Layout& a, const Layout& b){
	printf("  NV_ENC_PIC_PARAMS 11.1 -> 12.1 (offset,size):\n");
	for(const AbiRecord& r : a.all){
		if(strcmp(r.strct, "NV_ENC_PIC_PARAMS") || r.kind == AbiKind::Struct){ continue; }
		const AbiRecord* o = b.Find(r.strct, r.member);
		printf("    %-22s 11.1 (%4zu,%4zu)  12.1 (%4zu,%4zu)%s\n", r.member, r.offset, r.size, o ? o->offset : 0, o ? o->size : 0,
			o && o->offset != r.offset ? "  moved" : "");
	}
	for(const AbiRecord& r : b.all){
		if(!strcmp(r.strct, "NV_ENC_PIC_PARAMS") && r.kind != AbiKind::Struct && !a.Find(r.strct, r.member)){
			printf("    %-22s 11.1 absent       12.1 (%4zu,%4zu)  (12.1 only)\n", r.member, r.offset, r.size);
		}
	}
}

void CheckPicTable(const Layout& a, const Layout& b){
	printf("== B. NV_ENC_PIC_PARAMS translation table vs the real headers ==\n");
	const AbiRecord* s11 = a.Find("NV_ENC_PIC_PARAMS", "");
	const AbiRecord* s12 = b.Find("NV_ENC_PIC_PARAMS", "");
	Check(s11 && s11->size == NvencPicAbi::kSize11, "sizeof(NV_ENC_PIC_PARAMS) 11.1 = %zu, table says %zu", s11 ? s11->size : 0, NvencPicAbi::kSize11);
	Check(s12 && s12->size == NvencPicAbi::kSize12, "sizeof(NV_ENC_PIC_PARAMS) 12.1 = %zu, table says %zu", s12 ? s12->size : 0, NvencPicAbi::kSize12);
	printf("  sizeof 11.1 = %zu, 12.1 = %zu\n", s11 ? s11->size : 0, s12 ? s12->size : 0);
	const AbiRecord* cu = a.Find("NV_ENC_PIC_PARAMS", "codecPicParams");
	Check(cu && cu->offset == NvencPicAbi::kCodecUnionOffset && cu->size == NvencPicAbi::kCodecUnionSize11, "11.1 codecPicParams (%zu,%zu) vs table", cu ? cu->offset : 0, cu ? cu->size : 0);
	const AbiRecord* cu12 = b.Find("NV_ENC_PIC_PARAMS", "codecPicParams");
	Check(cu12 && cu12->offset == NvencPicAbi::kCodecUnionOffset, "12.1 codecPicParams offset");
	// 11.1 has no AV1 picture params; its union holds exactly H264, HEVC and reserved
	Check(a.Find("NV_ENC_CODEC_PIC_PARAMS", "h264PicParams") && a.Find("NV_ENC_CODEC_PIC_PARAMS", "hevcPicParams") && !a.Find("NV_ENC_CODEC_PIC_PARAMS", "av1PicParams"),
		"11.1 codec union members");
	Check(b.Find("NV_ENC_CODEC_PIC_PARAMS", "av1PicParams") != nullptr, "12.1 codec union has the AV1 member");
	for(const char* sub : { "NV_ENC_PIC_PARAMS_H264", "NV_ENC_PIC_PARAMS_HEVC" }){
		const AbiRecord* x = a.Find(sub, ""); const AbiRecord* y = b.Find(sub, "");
		Check(x && y && x->size == NvencPicAbi::kCodecUnionSize11 && y->size == NvencPicAbi::kCodecUnionSize11, "%s keeps its 1536-byte size in 12.1", sub);
	}

	const Scope head = { "NV_ENC_PIC_PARAMS", NvencPicAbi::kRowsHead, sizeof(NvencPicAbi::kRowsHead) / sizeof(NvencPicAbi::Span), "head" };
	const Scope tail = { "NV_ENC_PIC_PARAMS", NvencPicAbi::kRowsTail, sizeof(NvencPicAbi::kRowsTail) / sizeof(NvencPicAbi::Span), "tail" };
	const Scope h264 = { "NV_ENC_PIC_PARAMS_H264", NvencPicAbi::kRowsH264, sizeof(NvencPicAbi::kRowsH264) / sizeof(NvencPicAbi::Span), "H264" };
	const Scope hevc = { "NV_ENC_PIC_PARAMS_HEVC", NvencPicAbi::kRowsHevc, sizeof(NvencPicAbi::kRowsHevc) / sizeof(NvencPicAbi::Span), "HEVC" };
	for(const Scope& sc : { head, tail, h264, hevc }){ CheckScopeAgainstHeaders(a, b, sc); }
	CheckNameCoverage(a, "NV_ENC_PIC_PARAMS", { head, tail });
	CheckNameCoverage(a, "NV_ENC_PIC_PARAMS_H264", { h264 });
	CheckNameCoverage(a, "NV_ENC_PIC_PARAMS_HEVC", { hevc });

	// byte coverage: head + codec union + tail tile all of sizeof(11.1)
	size_t covered = 0;
	for(const auto& s : NvencPicAbi::kRowsHead){ covered += s.size; }
	covered += NvencPicAbi::kCodecUnionSize11;
	for(const auto& s : NvencPicAbi::kRowsTail){ covered += s.size; }
	Check(covered == s11->size, "table covers %zu of %zu bytes of the 11.1 struct", covered, s11->size);

	// destinations: disjoint, inside the 12.1 struct, for every codec pairing
	const int codecs[] = { NvencPicAbi::kCodecHevc, NvencPicAbi::kCodecH264, NvencPicAbi::kCodecAv1, NvencPicAbi::kCodecUnknown };
	for(int layout : codecs){
		for(int session : codecs){
			std::vector<std::pair<size_t, size_t>> dst;
			const NvencPicAbi::Table codec = NvencPicAbi::CodecTable(layout, session);
			auto add = [&](const NvencPicAbi::Span* sp, size_t n, size_t base){
				for(size_t i = 0; i < n; i++){ if(sp[i].action == NvencPicAbi::Action::Copy){ dst.push_back({ base + sp[i].off12, base + sp[i].off12 + sp[i].size }); } }
			};
			add(NvencPicAbi::kRowsHead, sizeof(NvencPicAbi::kRowsHead) / sizeof(NvencPicAbi::Span), 0);
			add(codec.spans, codec.count, NvencPicAbi::kCodecUnionOffset);
			add(NvencPicAbi::kRowsTail, sizeof(NvencPicAbi::kRowsTail) / sizeof(NvencPicAbi::Span), 0);
			bool ok = true;
			for(size_t i = 0; i < dst.size(); i++){
				if(dst[i].second > NvencPicAbi::kSize12){ ok = false; }
				for(size_t j = i + 1; j < dst.size(); j++){ if(dst[i].first < dst[j].second && dst[j].first < dst[i].second){ ok = false; } }
			}
			Check(ok, "copy destinations overlap or leave the 12.1 struct for layout %d / session %d", layout, session);
		}
	}

	// 12.1 members that are not a Copy destination must be known 12.1-only or reserved
	std::set<std::string> copied;
	for(const auto& s : NvencPicAbi::kRowsHead){ if(s.action == NvencPicAbi::Action::Copy){ copied.insert(s.name); } }
	for(const auto& s : NvencPicAbi::kRowsTail){ if(s.action == NvencPicAbi::Action::Copy){ copied.insert(s.name); } }
	const std::set<std::string> zeroed12 = { "version", "codecPicParams", "meExternalSbHints", "meSbHintsCount", "stateBufferIdx", "outputReconBuffer" };
	for(const AbiRecord& r : b.all){
		if(strcmp(r.strct, "NV_ENC_PIC_PARAMS") || r.kind == AbiKind::Struct || IsReserved(r.member)){ continue; }
		Check(copied.count(r.member) || zeroed12.count(r.member), "12.1 NV_ENC_PIC_PARAMS member %s is neither copied nor a known 12.1-only member", r.member);
	}
	// the 12.1-only members must not be a destination of any copy
	for(const char* m : { "meExternalSbHints", "meSbHintsCount", "stateBufferIdx", "outputReconBuffer" }){
		const AbiRecord* r = b.Find("NV_ENC_PIC_PARAMS", m);
		bool hit = false;
		for(const auto& s : NvencPicAbi::kRowsTail){
			if(s.action == NvencPicAbi::Action::Copy && r && s.off12 < r->offset + r->size && r->offset < (size_t)s.off12 + s.size){ hit = true; }
		}
		Check(r && !hit, "12.1-only member %s is overwritten by a copy", m);
	}
	// the tap's own qpDeltaMap constants match the table and both headers
	const AbiRecord* q11 = a.Find("NV_ENC_PIC_PARAMS", "qpDeltaMap"); const AbiRecord* q12 = b.Find("NV_ENC_PIC_PARAMS", "qpDeltaMap");
	Check(q11 && q12 && q11->offset == NvencPicAbi::kQpDeltaMap11Offset && q12->offset == NvencPicAbi::kQpDeltaMap12Offset, "qpDeltaMap constants vs headers");
	Dump(a, b);
}

// ------------------------------- C -------------------------------
void Fill(std::vector<unsigned char>& v){ for(size_t i = 0; i < v.size(); i++){ v[i] = (unsigned char)((i * 7 + 13) | 1); } } // every byte nonzero

void CheckTranslate(const Layout& a, const Layout& b){
	printf("== C. runtime translation ==\n");
	using namespace NvencPicAbi;
	const int codecs[] = { kCodecHevc, kCodecH264, kCodecAv1, kCodecUnknown };
	for(int layout : codecs){
		for(int session : codecs){
			std::vector<unsigned char> caller(kSize11), out(kSize12 + 64, 0xEE);
			Fill(caller);
			Hazard hazards[kMaxHazards];
			const size_t n = Translate(caller.data(), out.data(), layout, session, hazards);
			// expected image and hazard list from the table, walked independently of Apply()
			std::vector<unsigned char> expect(kSize12, 0);
			std::vector<std::pair<size_t, size_t>> hazardRows;
			// AV1 codec override: the ME hint rows are not forwarded (and reported)
			const bool drop = layout != kCodecAv1 && session == kCodecAv1;
			Check(DropsMeHints(layout, session) == drop, "DropsMeHints(%d, %d)", layout, session);
			auto walk = [&](const Span* sp, size_t cnt, size_t base){
				for(size_t i = 0; i < cnt; i++){
					const bool notForwarded = sp[i].action == Action::Copy && sp[i].meHint && drop;
					if(sp[i].action == Action::Copy && !notForwarded){ memcpy(expect.data() + base + sp[i].off12, caller.data() + base + sp[i].off11, sp[i].size); }
					if(notForwarded || sp[i].action == Action::Reserved || sp[i].action == Action::Untranslated){ hazardRows.push_back({ base + sp[i].off11, sp[i].size }); }
				}
			};
			walk(kRowsHead, sizeof(kRowsHead) / sizeof(Span), 0);
			const Table codec = CodecTable(layout, session);
			walk(codec.spans, codec.count, kCodecUnionOffset);
			walk(kRowsTail, sizeof(kRowsTail) / sizeof(Span), 0);
			Check(memcmp(out.data(), expect.data(), kSize12) == 0, "translate image differs from the table for layout %d / session %d", layout, session);
			bool guard = true;
			for(size_t i = kSize12; i < out.size(); i++){ if(out[i] != 0xEE){ guard = false; } }
			Check(guard, "translate wrote past the 12.1 struct for layout %d / session %d", layout, session);
			bool hazardsMatch = n == hazardRows.size();
			for(size_t i = 0; hazardsMatch && i < n; i++){ hazardsMatch = hazards[i].offset11 == hazardRows[i].first && hazards[i].firstNonzero == hazardRows[i].first; }
			Check(hazardsMatch, "hazard list differs from the table's reserved/untranslated rows for layout %d / session %d (%zu vs %zu)", layout, session, n, hazardRows.size());
			// an all-zero reserved area is silent
			std::vector<unsigned char> clean(kSize11, 0);
			Check(Translate(clean.data(), out.data(), layout, session, hazards) == 0, "zero caller reported hazards for layout %d / session %d", layout, session);
			Check(*std::max_element(out.begin(), out.begin() + kSize12) == 0, "zero caller produced nonzero output for layout %d / session %d", layout, session);
		}
	}
	// codec rows are only live for a matching layout; everything else drops the union loudly
	{
		std::vector<unsigned char> caller(kSize11, 0), out(kSize12);
		caller[kCodecUnionOffset + 8] = 0x5A; // inside the union
		Hazard h[kMaxHazards];
		Check(Translate(caller.data(), out.data(), kCodecHevc, kCodecAv1, h) == 1 && h[0].codecRow && h[0].firstNonzero == kCodecUnionOffset + 8, "HEVC caller on an AV1 session: union byte reported");
		Check(out[kCodecUnionOffset + 8] == 0, "HEVC caller on an AV1 session: union delivered as zero");
		Check(Translate(caller.data(), out.data(), kCodecHevc, kCodecHevc, h) == 0 && out[kCodecUnionOffset + 8] == 0x5A, "HEVC caller on an HEVC session: temporalId copied");
	}

	// the rows flagged as external ME hints are exactly the three ME hint members
	{
		std::set<std::string> flagged;
		const Span* groups[2] = { kRowsHead, kRowsTail };
		const size_t counts[2] = { sizeof(kRowsHead) / sizeof(Span), sizeof(kRowsTail) / sizeof(Span) };
		for(int g = 0; g < 2; g++){ for(size_t i = 0; i < counts[g]; i++){ if(groups[g][i].meHint){ flagged.insert(groups[g][i].name); } } }
		Check(flagged == std::set<std::string>({ "meHintCountsPerBlock", "meExternalHints", "meHintRefPicDist" }), "ME hint rows flagged: %zu", flagged.size());
		const AbiRecord* c = b.Find("NV_ENC_PIC_PARAMS", "meHintCountsPerBlock"); const AbiRecord* h = b.Find("NV_ENC_PIC_PARAMS", "meExternalHints"); const AbiRecord* d = b.Find("NV_ENC_PIC_PARAMS", "meHintRefPicDist");
		Check(c && h && d && c->offset == kMeHintCounts12Offset && c->size == kMeHintCounts12Size && h->offset == kMeExternalHints12Offset && d->offset == kMeHintRefPicDist12Offset,
			"12.1 ME hint slots used by the pass-through scrub match the header");
		// AV1 swap: hints are not forwarded and are reported; HEVC and H264 sessions (incl. HEVC -> H264) forward them
		std::vector<unsigned char> caller(kSize11, 0), out(kSize12);
		const AbiRecord* a11 = a.Find("NV_ENC_PIC_PARAMS", "meHintCountsPerBlock");
		if(a11){ caller[a11->offset] = 1; }
		Hazard hz[kMaxHazards];
		for(int layout : { kCodecHevc, kCodecH264 }){
			Check(Translate(caller.data(), out.data(), layout, kCodecAv1, hz) == 1 && hz[0].span->meHint && out[c->offset] == 0, "AV1 swap drops the hint counts (layout %d)", layout);
			for(int session : { kCodecHevc, kCodecH264 }){
				Translate(caller.data(), out.data(), layout, session, hz);
				Check(out[c->offset] == 1, "hints forwarded for layout %d on session %d", layout, session);
			}
		}
	}

	// ---- #42: external ME hints, offsets taken from the real headers ----
	{
		const char* meNames[] = { "meHintCountsPerBlock", "meExternalHints", "meHintRefPicDist", "qpDeltaMap", "qpDeltaMapSize" };
		std::vector<unsigned char> caller(kSize11, 0), out(kSize12, 0);
		const AbiRecord* r11[5]; const AbiRecord* r12[5];
		bool have = true;
		for(int i = 0; i < 5; i++){ r11[i] = a.Find("NV_ENC_PIC_PARAMS", meNames[i]); r12[i] = b.Find("NV_ENC_PIC_PARAMS", meNames[i]); have = have && r11[i] && r12[i]; }
		Check(have, "ME hint members exist in both headers");
		if(have){
			// vrlink 2.19.6 shape: numCandsPerBlk16x16 = 1 for L0, refPicDist[0] = 1, hint pointer set
			for(int i = 0; i < 5; i++){ for(size_t k = 0; k < r11[i]->size; k++){ caller[r11[i]->offset + k] = (unsigned char)(0x40 + i * 0x10 + k); } }
			Hazard h[kMaxHazards];
			Check(Translate(caller.data(), out.data(), kCodecHevc, kCodecHevc, h) == 0, "#42 frame produced hazards");
			for(int i = 0; i < 5; i++){
				Check(memcmp(out.data() + r12[i]->offset, caller.data() + r11[i]->offset, r11[i]->size) == 0, "#42: %s 11.1 offset %zu not delivered at 12.1 offset %zu", meNames[i], r11[i]->offset, r12[i]->offset);
			}
			printf("  #42: meHintCountsPerBlock %zu->%zu, meExternalHints %zu->%zu, meHintRefPicDist %zu->%zu, qpDeltaMap %zu->%zu\n",
				r11[0]->offset, r12[0]->offset, r11[1]->offset, r12[1]->offset, r11[2]->offset, r12[2]->offset, r11[3]->offset, r12[3]->offset);
		}
	}
}

// the hint element and count structs are passed by pointer / embedded unchanged
void CheckPointees(const Layout& a, const Layout& b){
	printf("== pointee layouts reached through NV_ENC_PIC_PARAMS pointers ==\n");
	for(const char* s : { "NVENC_EXTERNAL_ME_HINT", "NVENC_EXTERNAL_ME_HINT_COUNTS_PER_BLOCKTYPE", "NV_ENC_SEI_PAYLOAD", "NV_ENC_PIC_PARAMS_H264_EXT", "NV_ENC_PIC_PARAMS_MVC" }){
		const AbiRecord* x = a.Find(s, ""); const AbiRecord* y = b.Find(s, "");
		Check(x && y && x->size == y->size, "%s size 11.1 %zu vs 12.1 %zu", s, x ? x->size : 0, y ? y->size : 0);
		printf("  %-46s sizeof %zu (11.1) %zu (12.1)\n", s, x ? x->size : 0, y ? y->size : 0);
		for(const AbiRecord& r : a.all){
			if(strcmp(r.strct, s) || r.kind == AbiKind::Struct || IsReserved(r.member)){ continue; }
			const AbiRecord* o = b.Find(s, r.member);
			Check(o && o->kind == r.kind && o->offset == r.offset && o->size == r.size, "%s.%s differs between 11.1 and 12.1", s, r.member);
		}
	}
}
} // namespace

int main(){
	const Layout a = Load(AbiEmit11), b = Load(AbiEmit12);
	printf("11.1 records: %zu (%zu structs), 12.1 records: %zu\n", a.all.size(), a.structs.size(), b.all.size());
	CheckRetaggedStructs(a, b);
	CheckPicTable(a, b);
	CheckPointees(a, b);
	CheckTranslate(a, b);
	printf("\nNVENC ABI tests: %d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
