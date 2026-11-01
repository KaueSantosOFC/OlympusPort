#pragma once

typedef struct {
	const unsigned char * Buffer;
	int Position;
} BitReaderCxt;

// Make MSVC compiler happy. Leave const in for value parameters

#include "utility.h"

void InitBitReaderCxt(BitReaderCxt* br, const void * buffer);
int PeekIntFallback(BitReaderCxt* br, int bitCount);
void AlignPosition(BitReaderCxt* br, const unsigned int multiple);

/* gow3 (A194): the readers inline (ReadHuffmanValue and PeekInt were ~3.5% of a core in the crowded fights) */
static inline int PeekInt(BitReaderCxt* br, const int bits)
{
	const int byteIndex = br->Position / 8;
	const int bitIndex = br->Position % 8;
	const unsigned char* buffer = br->Buffer;

	if (bits <= 9)
	{
		int value = buffer[byteIndex] << 8 | buffer[byteIndex + 1];
		value &= 0xFFFF >> bitIndex;
		value >>= 16 - bits - bitIndex;
		return value;
	}

	if (bits <= 17)
	{
		int value = buffer[byteIndex] << 16 | buffer[byteIndex + 1] << 8 | buffer[byteIndex + 2];
		value &= 0xFFFFFF >> bitIndex;
		value >>= 24 - bits - bitIndex;
		return value;
	}

	if (bits <= 25)
	{
		/* as upstream, signed (a set top bit at bit 0 sign-extends): the output unchanged */
		int value = buffer[byteIndex] << 24
			| buffer[byteIndex + 1] << 16
			| buffer[byteIndex + 2] << 8
			| buffer[byteIndex + 3];

		value &= (int)(0xFFFFFFFF >> bitIndex);
		value >>= 32 - bits - bitIndex;
		return value;
	}
	return PeekIntFallback(br, bits);
}

static inline int ReadInt(BitReaderCxt* br, const int bits)
{
	const int value = PeekInt(br, bits);
	br->Position += bits;
	return value;
}

static inline int ReadSignedInt(BitReaderCxt* br, const int bits)
{
	const int value = PeekInt(br, bits);
	br->Position += bits;
	return SignExtend32(value, bits);
}

static inline int ReadOffsetBinary(BitReaderCxt* br, const int bits)
{
	const int offset = 1 << (bits - 1);
	const int value = PeekInt(br, bits) - offset;
	br->Position += bits;
	return value;
}
