#pragma once
#include <cstddef>

enum class AbiKind { Struct, Field, Bits };

// Struct: size = sizeof, offset 0. Field: offset/size in bytes. Bits: offset = first bit
// index inside the struct, size = bit width.
struct AbiRecord {
	const char* strct;
	const char* member;
	AbiKind kind;
	size_t offset;
	size_t size;
};

// Returns the total record count; copies at most `cap` records into `out`.
extern "C" size_t AbiEmit11(AbiRecord* out, size_t cap);
extern "C" size_t AbiEmit12(AbiRecord* out, size_t cap);
