#pragma once

#define FALSE 0
#define TRUE 1

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* gow3 (A194): the small helpers inline (called per spectral value, across files) */
static inline int Max(int a, int b) { return a > b ? a : b; }
static inline int Min(int a, int b) { return a > b ? b : a; }
unsigned int BitReverse32(unsigned int value, int bitCount);
static inline int SignExtend32(int value, int bits)
{
	const int shift = 8 * (int)sizeof(int) - bits;
	return (int)((unsigned int)value << shift) >> shift;
}
static inline short Clamp16(int value)
{
	return value > 32767 ? 32767 : value < -32768 ? -32768 : (short)value;
}
int Round(double x);
