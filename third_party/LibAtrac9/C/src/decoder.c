#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include "decoder.h"
#include "band_extension.h"
#include "bit_reader.h"
#include "imdct.h"
#include "quantization.h"
#include "tables.h"
#include "unpack.h"
#include "utility.h"
#include <string.h>

static At9Status DecodeFrame(Frame* frame, BitReaderCxt* br);
static void ImdctBlock(Block* block);
static void ApplyIntensityStereo(Block* block);
static void PcmFloatToShort(Frame* frame, short* pcmOut);

At9Status Decode(Atrac9Handle* handle, const unsigned char* audio, unsigned char* pcm, int* bytesUsed)
{
	BitReaderCxt br;
	InitBitReaderCxt(&br, audio);
	ERROR_CHECK(DecodeFrame(&handle->Frame, &br));

	PcmFloatToShort(&handle->Frame, (short*)pcm);

	*bytesUsed = br.Position / 8;
	return ERR_SUCCESS;
}

static At9Status DecodeFrame(Frame* frame, BitReaderCxt* br)
{
	ERROR_CHECK(UnpackFrame(frame, br));

	for (int i = 0; i < frame->Config->ChannelConfig.BlockCount; i++)
	{
		Block* block = &frame->Blocks[i];

		DequantizeSpectra(block);
		ApplyIntensityStereo(block);
		ScaleSpectrumBlock(block);
		ApplyBandExtension(block);
		ImdctBlock(block);
	}

	return ERR_SUCCESS;
}

void PcmFloatToShort(Frame* frame, short* pcmOut)
{
	const int channelCount = frame->Config->ChannelCount;
	const int sampleCount = frame->Config->FrameSamples;
	Channel** channels = frame->Channels;
	int i = 0;
#ifdef __aarch64__
	/* gow3 (log 214): Clamp16(Round(x)) = floor(x + 0.5) saturated to 16 bits, two samples per
	 * NEON instruction (the per-sample double path was ~0.8% of the CPU in fights) */
	if (channelCount == 2 && !(sampleCount & 1))
	{
		const double* l = channels[0]->Pcm;
		const double* r = channels[1]->Pcm;
		const float64x2_t half = vdupq_n_f64(0.5);
		for (int smpl = 0; smpl < sampleCount; smpl += 2)
		{
			const int32x2_t li = vqmovn_s64(vcvtmq_s64_f64(vaddq_f64(vld1q_f64(l + smpl), half)));
			const int32x2_t ri = vqmovn_s64(vcvtmq_s64_f64(vaddq_f64(vld1q_f64(r + smpl), half)));
			const int32x4_t lr = vcombine_s32(vzip1_s32(li, ri), vzip2_s32(li, ri)); /* L0 R0 L1 R1 */
			vst1_s16(pcmOut + 2 * smpl, vqmovn_s32(lr));
		}
		return;
	}
	if (channelCount == 1 && !(sampleCount & 3))
	{
		const double* m = channels[0]->Pcm;
		const float64x2_t half = vdupq_n_f64(0.5);
		for (int smpl = 0; smpl < sampleCount; smpl += 4)
		{
			const int32x2_t a = vqmovn_s64(vcvtmq_s64_f64(vaddq_f64(vld1q_f64(m + smpl), half)));
			const int32x2_t b = vqmovn_s64(vcvtmq_s64_f64(vaddq_f64(vld1q_f64(m + smpl + 2), half)));
			vst1_s16(pcmOut + smpl, vqmovn_s32(vcombine_s32(a, b)));
		}
		return;
	}
#endif

	for (int smpl = 0; smpl < sampleCount; smpl++)
	{
		for (int ch = 0; ch < channelCount; ch++, i++)
		{
			pcmOut[i] = Clamp16(Round(channels[ch]->Pcm[smpl]));
		}
	}
}

static void ImdctBlock(Block* block)
{
	for (int i = 0; i < block->ChannelCount; i++)
	{
		Channel* channel = &block->Channels[i];

		RunImdct(&channel->Mdct, channel->Spectra, channel->Pcm);
	}
}

static void ApplyIntensityStereo(Block* block)
{
	if (block->BlockType != Stereo) return;

	const int totalUnits = block->QuantizationUnitCount;
	const int stereoUnits = block->StereoQuantizationUnit;
	if (stereoUnits >= totalUnits) return;

	Channel* source = &block->Channels[block->PrimaryChannelIndex == 0 ? 0 : 1];
	Channel* dest = &block->Channels[block->PrimaryChannelIndex == 0 ? 1 : 0];

	for (int i = stereoUnits; i < totalUnits; i++)
	{
		const int sign = block->JointStereoSigns[i];
		for (int sb = QuantUnitToCoeffIndex[i]; sb < QuantUnitToCoeffIndex[i + 1]; sb++)
		{
			if (sign > 0)
			{
				dest->Spectra[sb] = -source->Spectra[sb];
			}
			else
			{
				dest->Spectra[sb] = source->Spectra[sb];
			}
		}
	}
}

int GetCodecInfo(Atrac9Handle* handle, CodecInfo * pCodecInfo)
{
	pCodecInfo->Channels = handle->Config.ChannelCount;
	pCodecInfo->ChannelConfigIndex = handle->Config.ChannelConfigIndex;
	pCodecInfo->SamplingRate = handle->Config.SampleRate;
	pCodecInfo->SuperframeSize = handle->Config.SuperframeBytes;
	pCodecInfo->FramesInSuperframe = handle->Config.FramesPerSuperframe;
	pCodecInfo->FrameSamples = handle->Config.FrameSamples;
	pCodecInfo->Wlength = handle->Wlength;
	memcpy(pCodecInfo->ConfigData, handle->Config.ConfigData, CONFIG_DATA_SIZE);
	return ERR_SUCCESS;
}
