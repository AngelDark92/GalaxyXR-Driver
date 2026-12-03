// Layout probe: compiled twice, once against the real 11.1 header and once
// against the real 12.1 header (-DABI_ERA=11 / -DABI_ERA=12). Each build
// exports the same record list so NvencAbiTest.cpp can diff them. The field
// lists come from generate-abi-fields.cjs (parsed from the 11.1 header), so no
// member is picked by hand.
#include <windows.h>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>
#include "AbiRecord.h"

#if ABI_ERA == 11
#include "nvEncodeAPI11.h"
#define ABI_EMIT AbiEmit11
#define ABI_FIELDS "abi-fields-11.inc"
#elif ABI_ERA == 12
#include "nvEncodeAPI12.h"
#define ABI_EMIT AbiEmit12
#define ABI_FIELDS "abi-fields-12.inc"
#else
#error "ABI_ERA must be 11 or 12"
#endif

namespace {
void BitsOf(const unsigned char* p, size_t n, size_t* first, size_t* width){
	*first = (size_t)-1; *width = 0;
	for(size_t bit = 0; bit < n * 8; bit++){
		if(p[bit / 8] & (1u << (bit % 8))){ if(*first == (size_t)-1){ *first = bit; } (*width)++; }
	}
}
} // namespace

extern "C" size_t ABI_EMIT(AbiRecord* out, size_t cap){
	std::vector<AbiRecord> v;
#define ABI_STRUCT(S) v.push_back({ #S, "", AbiKind::Struct, 0, sizeof(S) });
#define ABI_FIELD(S, M) v.push_back({ #S, #M, AbiKind::Field, offsetof(S, M), sizeof(((S*)0)->M) });
#define ABI_BITS(S, M) { S s_; memset(&s_, 0, sizeof s_); s_.M = ~0u; size_t f_, w_; BitsOf((const unsigned char*)&s_, sizeof s_, &f_, &w_); v.push_back({ #S, #M, AbiKind::Bits, f_, w_ }); }
#include ABI_FIELDS
#undef ABI_STRUCT
#undef ABI_FIELD
#undef ABI_BITS
	const size_t n = v.size() < cap ? v.size() : cap;
	for(size_t i = 0; i < n; i++){ out[i] = v[i]; }
	return v.size();
}
