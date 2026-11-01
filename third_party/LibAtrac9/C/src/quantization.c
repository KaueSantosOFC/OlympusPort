#include "quantization.h"
#include "tables.h"
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

static void DequantizeQuantUnit(Channel* channel, int band);
static void ScaleSpectrumChannel(Channel* channel);

void DequantizeSpectra(Block* block)
{
	for (int i = 0; i < block->ChannelCount; i++)
	{
		Channel* channel = &block->Channels[i];

		for (int j = 0; j < channel->CodedQuantUnits; j++)
		{
			DequantizeQuantUnit(channel, j);
		}
		/* gow3 (A289): the coded units fill [0, their end) (QuantUnitToCoeffIndex: contiguous); only the rest zeroed */
		const int end = QuantUnitToCoeffIndex[channel->CodedQuantUnits];
		memset(channel->Spectra + end, 0, sizeof(channel->Spectra) - sizeof(double) * end);
	}
}

static void DequantizeQuantUnit(Channel* channel, int band)
{
	const int subBandIndex = QuantUnitToCoeffIndex[band];
	const int subBandCount = QuantUnitToCoeffCount[band];
	const double stepSize = QuantizerStepSize[channel->Precisions[band]];
	const double stepSizeFine = QuantizerFineStepSize[channel->PrecisionsFine[band]];
	const int* q = channel->QuantizedSpectra + subBandIndex;
	const int* qf = channel->QuantizedSpectraFine + subBandIndex;
	double* out = channel->Spectra + subBandIndex;

	int sb = 0;
#ifdef __aarch64__
	/* A289: two coefficients per instruction, the same products and sum (every unit's count is even) */
	const float64x2_t step = vdupq_n_f64(stepSize), stepFine = vdupq_n_f64(stepSizeFine);
	for (; sb + 2 <= subBandCount; sb += 2)
	{
		const float64x2_t coarse = vmulq_f64(vcvtq_f64_s64(vmovl_s32(vld1_s32(q + sb))), step);
		const float64x2_t fine = vmulq_f64(vcvtq_f64_s64(vmovl_s32(vld1_s32(qf + sb))), stepFine);
		vst1q_f64(out + sb, vaddq_f64(coarse, fine));
	}
#endif
	for (; sb < subBandCount; sb++)
	{
		const double coarse = q[sb] * stepSize;
		const double fine = qf[sb] * stepSizeFine;
		out[sb] = coarse + fine;
	}
}

void ScaleSpectrumBlock(Block* block)
 {
	 for (int i = 0; i < block->ChannelCount; i++)
	 {
		 ScaleSpectrumChannel(&block->Channels[i]);
	 }
 }

static void ScaleSpectrumChannel(Channel* channel)
{
	 const int quantUnitCount = channel->Block->QuantizationUnitCount;
	 double* spectra = channel->Spectra;

	 for (int i = 0; i < quantUnitCount; i++)
	 {
		 int sb = QuantUnitToCoeffIndex[i];
#ifdef __aarch64__
		 const float64x2_t scale = vdupq_n_f64(SpectrumScale[channel->ScaleFactors[i]]);
		 for (; sb + 2 <= QuantUnitToCoeffIndex[i + 1]; sb += 2)
		 {
			 vst1q_f64(spectra + sb, vmulq_f64(vld1q_f64(spectra + sb), scale));
		 }
#endif
		 for (; sb < QuantUnitToCoeffIndex[i + 1]; sb++)
		 {
			 spectra[sb] *= SpectrumScale[channel->ScaleFactors[i]];
		 }
	 }
 }