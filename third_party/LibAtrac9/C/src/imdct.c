#include <math.h>
#include <string.h>
#include "imdct.h"
#include "tables.h"

static void Dct4(Mdct* mdct, double* input, double* output);
static void RunImdctF32(Mdct* mdct, const double* input, double* output);

/* gow3 (log 212): the inverse MDCT in single precision on four lanes at a time (NEON on the
 * Switch, SSE on a PC build), ~4.4% of the CPU in fights was ATRAC9 decoding in double precision.
 * The output becomes 16-bit PCM; the error stays far below its step (tools/at9_imdct_test.c).
 * g_at9_imdct_f32 = 0 (live_cmd "at9f 0") runs the original double version below. */
volatile int g_at9_imdct_f32 = 1;

void RunImdct(Mdct* mdct, double* input, double* output)
{
	if (g_at9_imdct_f32) { RunImdctF32(mdct, input, output); return; }
	RunImdctRef(mdct, input, output);
}

void RunImdctRef(Mdct* mdct, double* input, double* output)
{
	const int size = 1 << mdct->Bits;
	const int half = size / 2;
	double dctOut[MAX_FRAME_SAMPLES];
	const double* window = ImdctWindow[mdct->Bits - 6];
	double* previous = mdct->ImdctPrevious;

	Dct4(mdct, input, dctOut);

	for (int i = 0; i < half; i++)
	{
		output[i] = window[i] * dctOut[i + half] + previous[i];
		output[i + half] = window[i + half] * -dctOut[size - 1 - i] - previous[i + half];
		previous[i] = window[size - 1 - i] * -dctOut[half - i - 1];
		previous[i + half] = window[half - i - 1] * dctOut[i];
	}
}

static void Dct4(Mdct* mdct, double* input, double* output)
{
	int MdctBits = mdct->Bits;
	int MdctSize = 1 << MdctBits;
	const int* shuffleTable = ShuffleTables[MdctBits];
	const double* sinTable = SinTables[MdctBits];
	const double* cosTable = CosTables[MdctBits];
	double dctTemp[MAX_FRAME_SAMPLES];

	int size = MdctSize;
	int lastIndex = size - 1;
	int halfSize = size / 2;

	for (int i = 0; i < halfSize; i++)
	{
		int i2 = i * 2;
		double a = input[i2];
		double b = input[lastIndex - i2];
		double sin = sinTable[i];
		double cos = cosTable[i];
		dctTemp[i2] = a * cos + b * sin;
		dctTemp[i2 + 1] = a * sin - b * cos;
	}
	int stageCount = MdctBits - 1;

	for (int stage = 0; stage < stageCount; stage++)
	{
		int blockCount = 1 << stage;
		int blockSizeBits = stageCount - stage;
		int blockHalfSizeBits = blockSizeBits - 1;
		int blockSize = 1 << blockSizeBits;
		int blockHalfSize = 1 << blockHalfSizeBits;
		sinTable = SinTables[blockHalfSizeBits];
		cosTable = CosTables[blockHalfSizeBits];

		for (int block = 0; block < blockCount; block++)
		{
			for (int i = 0; i < blockHalfSize; i++)
			{
				int frontPos = (block * blockSize + i) * 2;
				int backPos = frontPos + blockSize;
				double a = dctTemp[frontPos] - dctTemp[backPos];
				double b = dctTemp[frontPos + 1] - dctTemp[backPos + 1];
				double sin = sinTable[i];
				double cos = cosTable[i];
				dctTemp[frontPos] += dctTemp[backPos];
				dctTemp[frontPos + 1] += dctTemp[backPos + 1];
				dctTemp[backPos] = a * cos + b * sin;
				dctTemp[backPos + 1] = a * sin - b * cos;
			}
		}
	}

	for (int i = 0; i < MdctSize; i++)
	{
		output[i] = dctTemp[shuffleTable[i]];
	}
}
/* ---- single precision version (gow3) ---- */
#ifdef __aarch64__
#include <arm_neon.h>
/* lanes 3 2 1 0 */
static inline float32x4_t At9Rev4(float32x4_t v)
{
	const float32x4_t r = vrev64q_f32(v);
	return vextq_f32(r, r, 2);
}
#endif
typedef float At9V4 __attribute__((vector_size(16)));
typedef float At9V4u __attribute__((vector_size(16), aligned(4), may_alias));

static float s_sin_f[9][256] __attribute__((aligned(16)));
static float s_cos_f[9][256] __attribute__((aligned(16)));
static float s_window_f[3][256];
static unsigned short s_shuffle_f[3][256]; /* A289: ShuffleTables as indexes into Dct4F32's reim */
static int s_trig_ready, s_window_ready[3];

/* the same formulas as decinit.c (GenerateTrigTables, GenerateMdctWindow, GenerateImdctWindow),
 * evaluated in double and rounded once */
static void InitF32Tables(int frameBits)
{
	if (!s_trig_ready)
	{
		for (int bits = 0; bits < 9; bits++)
		{
			const int size = 1 << bits;
			for (int i = 0; i < size; i++)
			{
				const double value = M_PI * (4 * i + 1) / (4 * size);
				s_sin_f[bits][i] = (float)sin(value);
				s_cos_f[bits][i] = (float)cos(value);
			}
		}
		s_trig_ready = 1;
	}
	const int w = frameBits - 6;
	if (w >= 0 && w < 3 && !s_window_ready[w])
	{
		const int frameSize = 1 << frameBits;
		double mdct[256];
		for (int i = 0; i < frameSize; i++)
			mdct[i] = (sin(((i + 0.5) / frameSize - 0.5) * M_PI) + 1.0) * 0.5;
		for (int i = 0; i < frameSize; i++)
			s_window_f[w][i] = (float)(mdct[i] / (mdct[frameSize - 1 - i] * mdct[frameSize - 1 - i] + mdct[i] * mdct[i]));
		for (int i = 0; i < frameSize; i++)
		{
			const int j = ShuffleTables[frameBits][i];
			s_shuffle_f[w][i] = (unsigned short)((j & 1) ? frameSize / 2 + (j >> 1) : j >> 1);
		}
		s_window_ready[w] = 1;
	}
}

/* Dct4 with the (re, im) pairs as two arrays: every stage's butterflies run on contiguous lanes */
static void Dct4F32(int bits, const double* input, float* output)
{
	const int size = 1 << bits;
	const int half = size / 2;
	const int last = size - 1;
	/* A289: the real parts, then the imaginary ones, in one array (the output shuffle reads it by one index) */
	float reim[MAX_FRAME_SAMPLES] __attribute__((aligned(16)));
	float* re = reim;
	float* im = reim + half;

	const float* sinTable = s_sin_f[bits];
	const float* cosTable = s_cos_f[bits];
	int k = 0;
#ifdef __aarch64__
	/* A289: four pairs per step (the even inputs forwards, the odd ones from the end backwards), the same roundings */
	for (; k + 4 <= half; k += 4)
	{
		const float64x2x2_t e0 = vld2q_f64(input + 2 * k), e1 = vld2q_f64(input + 2 * k + 4);
		const float64x2x2_t o0 = vld2q_f64(input + last - 2 * k - 3), o1 = vld2q_f64(input + last - 2 * k - 7);
		const float32x4_t a = vcombine_f32(vcvt_f32_f64(e0.val[0]), vcvt_f32_f64(e1.val[0]));
		const float32x4_t b = vcombine_f32(vrev64_f32(vcvt_f32_f64(o0.val[1])), vrev64_f32(vcvt_f32_f64(o1.val[1])));
		const float32x4_t c = vld1q_f32(cosTable + k), sn = vld1q_f32(sinTable + k);
		vst1q_f32(re + k, vaddq_f32(vmulq_f32(a, c), vmulq_f32(b, sn)));
		vst1q_f32(im + k, vsubq_f32(vmulq_f32(a, sn), vmulq_f32(b, c)));
	}
#endif
	for (; k < half; k++)
	{
		const float a = (float)input[2 * k];
		const float b = (float)input[last - 2 * k];
		re[k] = a * cosTable[k] + b * sinTable[k];
		im[k] = a * sinTable[k] - b * cosTable[k];
	}

	const int stageCount = bits - 1;
	for (int stage = 0; stage < stageCount; stage++)
	{
		const int blockCount = 1 << stage;
		const int blockSizeBits = stageCount - stage;
		const int blockHalfSizeBits = blockSizeBits - 1;
		const int blockSize = 1 << blockSizeBits;
		const int blockHalfSize = 1 << blockHalfSizeBits;
		sinTable = s_sin_f[blockHalfSizeBits];
		cosTable = s_cos_f[blockHalfSizeBits];
		for (int block = 0; block < blockCount; block++)
		{
			float* fr = re + block * blockSize;
			float* fi = im + block * blockSize;
			float* br = fr + blockHalfSize;
			float* bi = fi + blockHalfSize;
			int i = 0;
			for (; i + 4 <= blockHalfSize; i += 4)
			{
				const At9V4 vfr = *(const At9V4u*)(fr + i), vfi = *(const At9V4u*)(fi + i);
				const At9V4 vbr = *(const At9V4u*)(br + i), vbi = *(const At9V4u*)(bi + i);
				const At9V4 s = *(const At9V4u*)(sinTable + i), c = *(const At9V4u*)(cosTable + i);
				const At9V4 a = vfr - vbr, b = vfi - vbi;
				*(At9V4u*)(fr + i) = vfr + vbr;
				*(At9V4u*)(fi + i) = vfi + vbi;
				*(At9V4u*)(br + i) = a * c + b * s;
				*(At9V4u*)(bi + i) = a * s - b * c;
			}
			for (; i < blockHalfSize; i++)
			{
				const float a = fr[i] - br[i];
				const float b = fi[i] - bi[i];
				fr[i] += br[i];
				fi[i] += bi[i];
				br[i] = a * cosTable[i] + b * sinTable[i];
				bi[i] = a * sinTable[i] - b * cosTable[i];
			}
		}
	}

	/* the interleaved index j of the original: pair j / 2, its real or imaginary part (A289: as one index into reim,
	 * InitF32Tables) */
	const unsigned short* shuffle = s_shuffle_f[bits - 6];
	for (int i = 0; i < size; i++)
	{
		output[i] = reim[shuffle[i]];
	}
}

static void RunImdctF32(Mdct* mdct, const double* input, double* output)
{
	const int bits = mdct->Bits;
	const int size = 1 << bits;
	const int half = size / 2;
	if (bits < 6 || bits > 8)
	{
		RunImdctRef(mdct, (double*)input, output);
		return;
	}
	InitF32Tables(bits);
	float dctOut[MAX_FRAME_SAMPLES] __attribute__((aligned(16)));
	const float* window = s_window_f[bits - 6];
	float* previous = mdct->ImdctPreviousF;

	Dct4F32(bits, input, dctOut);

	/* A289: each product in single precision, the sums in double, as before; the overlap kept as floats (the same
	 * values: products of floats). Four lanes at a time on the Switch (the reversed reads turned in registers) */
	int i = 0;
#ifdef __aarch64__
	for (; i + 4 <= half; i += 4)
	{
		const float32x4_t w0 = vld1q_f32(window + i);
		const float32x4_t w1 = vld1q_f32(window + i + half);
		const float32x4_t w2 = At9Rev4(vld1q_f32(window + size - 4 - i));     /* window[size - 1 - i - k] */
		const float32x4_t w3 = At9Rev4(vld1q_f32(window + half - 4 - i));     /* window[half - 1 - i - k] */
		const float32x4_t d0 = vld1q_f32(dctOut + i + half);
		const float32x4_t d1 = At9Rev4(vld1q_f32(dctOut + size - 4 - i));     /* dctOut[size - 1 - i - k] */
		const float32x4_t d2 = At9Rev4(vld1q_f32(dctOut + half - 4 - i));     /* dctOut[half - 1 - i - k] */
		const float32x4_t d3 = vld1q_f32(dctOut + i);
		const float32x4_t p0 = vld1q_f32(previous + i);
		const float32x4_t p1 = vld1q_f32(previous + i + half);
		const float32x4_t m0 = vmulq_f32(w0, d0);
		const float32x4_t m1 = vmulq_f32(w1, vnegq_f32(d1));
		vst1q_f64(output + i, vaddq_f64(vcvt_f64_f32(vget_low_f32(m0)), vcvt_f64_f32(vget_low_f32(p0))));
		vst1q_f64(output + i + 2, vaddq_f64(vcvt_high_f64_f32(m0), vcvt_high_f64_f32(p0)));
		vst1q_f64(output + i + half, vsubq_f64(vcvt_f64_f32(vget_low_f32(m1)), vcvt_f64_f32(vget_low_f32(p1))));
		vst1q_f64(output + i + half + 2, vsubq_f64(vcvt_high_f64_f32(m1), vcvt_high_f64_f32(p1)));
		vst1q_f32(previous + i, vmulq_f32(w2, vnegq_f32(d2)));
		vst1q_f32(previous + i + half, vmulq_f32(w3, d3));
	}
#endif
	for (; i < half; i++)
	{
		output[i] = (double)(window[i] * dctOut[i + half]) + previous[i];
		output[i + half] = (double)(window[i + half] * -dctOut[size - 1 - i]) - previous[i + half];
		previous[i] = window[size - 1 - i] * -dctOut[half - i - 1];
		previous[i + half] = window[half - i - 1] * dctOut[i];
	}
}

