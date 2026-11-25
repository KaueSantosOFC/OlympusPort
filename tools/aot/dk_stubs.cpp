// Generated stubs of the deko3d functions the renderer links against (tools/aot host build: never called on the
// translation path). Prototypes from third_party/deko3d/include/deko3d.h.
#include <deko3d.h>
extern "C" {
void dkCmdBufAddMemory(DkCmdBuf obj, DkMemBlock mem, uint32_t offset, uint32_t size) {}
void dkCmdBufBarrier(DkCmdBuf obj, DkBarrier mode, uint32_t invalidateFlags) {}
void dkCmdBufBindBlendStates(DkCmdBuf obj, uint32_t firstId, DkBlendState const states[], uint32_t numStates) {}
void dkCmdBufBindColorState(DkCmdBuf obj, DkColorState const* state) {}
void dkCmdBufBindColorWriteState(DkCmdBuf obj, DkColorWriteState const* state) {}
void dkCmdBufBindDepthStencilState(DkCmdBuf obj, DkDepthStencilState const* state) {}
void dkCmdBufBindIdxBuffer(DkCmdBuf obj, DkIdxFormat format, DkGpuAddr address) {}
void dkCmdBufBindImageDescriptorSet(DkCmdBuf obj, DkGpuAddr setAddr, uint32_t numDescriptors) {}
void dkCmdBufBindImages(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkResHandle const handles[], uint32_t numHandles) {}
void dkCmdBufBindRasterizerState(DkCmdBuf obj, DkRasterizerState const* state) {}
void dkCmdBufBindRenderTargets(DkCmdBuf obj, DkImageView const* const colorTargets[], uint32_t numColorTargets, DkImageView const* depthTarget) {}
void dkCmdBufBindSamplerDescriptorSet(DkCmdBuf obj, DkGpuAddr setAddr, uint32_t numDescriptors) {}
void dkCmdBufBindShaders(DkCmdBuf obj, uint32_t stageMask, DkShader const* const shaders[], uint32_t numShaders) {}
void dkCmdBufBindStorageBuffers(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers) {}
void dkCmdBufBindTextures(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkResHandle const handles[], uint32_t numHandles) {}
void dkCmdBufBindUniformBuffers(DkCmdBuf obj, DkStage stage, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers) {}
void dkCmdBufBindVtxAttribState(DkCmdBuf obj, DkVtxAttribState const attribs[], uint32_t numAttribs) {}
void dkCmdBufBindVtxBuffers(DkCmdBuf obj, uint32_t firstId, DkBufExtents const buffers[], uint32_t numBuffers) {}
void dkCmdBufBindVtxBufferState(DkCmdBuf obj, DkVtxBufferState const buffers[], uint32_t numBuffers) {}
void dkCmdBufBlitImage(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkImageView const* dstView, DkImageRect const* dstRect, uint32_t flags, uint32_t factor) {}
void dkCmdBufClear(DkCmdBuf obj) {}
void dkCmdBufClearColor(DkCmdBuf obj, uint32_t targetId, uint32_t clearMask, const void* clearData) {}
void dkCmdBufClearDepthStencil(DkCmdBuf obj, bool clearDepth, float depthValue, uint8_t stencilMask, uint8_t stencilValue) {}
void dkCmdBufCopyBuffer(DkCmdBuf obj, DkGpuAddr srcAddr, DkGpuAddr dstAddr, uint32_t size) {}
void dkCmdBufCopyBufferToImage(DkCmdBuf obj, DkCopyBuf const* src, DkImageView const* dstView, DkImageRect const* dstRect, uint32_t flags) {}
void dkCmdBufCopyImage(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkImageView const* dstView, DkImageRect const* dstRect, uint32_t flags) {}
void dkCmdBufCopyImageToBuffer(DkCmdBuf obj, DkImageView const* srcView, DkImageRect const* srcRect, DkCopyBuf const* dst, uint32_t flags) {}
DkCmdBuf dkCmdBufCreate(DkCmdBufMaker const* maker) { return {}; }
void dkCmdBufDispatchCompute(DkCmdBuf obj, uint32_t numGroupsX, uint32_t numGroupsY, uint32_t numGroupsZ) {}
void dkCmdBufDraw(DkCmdBuf obj, DkPrimitive prim, uint32_t vertexCount, uint32_t instanceCount, uint32_t firstVertex, uint32_t firstInstance) {}
void dkCmdBufDrawIndexed(DkCmdBuf obj, DkPrimitive prim, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance) {}
DkCmdList dkCmdBufFinishList(DkCmdBuf obj) { return {}; }
void dkCmdBufPushConstants(DkCmdBuf obj, DkGpuAddr uboAddr, uint32_t uboSize, uint32_t offset, uint32_t size, const void* data) {}
void dkCmdBufReportCounter(DkCmdBuf obj, DkCounter type, DkGpuAddr addr) {}
void dkCmdBufResetCounter(DkCmdBuf obj, DkCounter type) {}
void dkCmdBufSetBlendConst(DkCmdBuf obj, float red, float green, float blue, float alpha) {}
void dkCmdBufSetDepthBias(DkCmdBuf obj, float constantFactor, float clamp, float slopeFactor) {}
void dkCmdBufSetDepthBounds(DkCmdBuf obj, bool enable, float near, float far) {}
void dkCmdBufSetScissors(DkCmdBuf obj, uint32_t firstId, DkScissor const scissors[], uint32_t numScissors) {}
void dkCmdBufSetViewports(DkCmdBuf obj, uint32_t firstId, DkViewport const viewports[], uint32_t numViewports) {}
void dkCmdBufSetViewportSwizzles(DkCmdBuf obj, uint32_t firstId, DkViewportSwizzle const swizzles[], uint32_t numSwizzles) {}
DkDevice dkDeviceCreate(DkDeviceMaker const* maker) { return {}; }
DkResult dkFenceWait(DkFence* obj, int64_t timeout_ns) { return {}; }
void dkImageDescriptorInitialize(DkImageDescriptor* obj, DkImageView const* view, bool usesLoadOrStore, bool decayMS) {}
DkGpuAddr dkImageGetGpuAddr(DkImage const* obj) { return {}; }
void dkImageInitialize(DkImage* obj, DkImageLayout const* layout, DkMemBlock memBlock, uint32_t offset) {}
uint32_t dkImageLayoutGetAlignment(DkImageLayout const* obj) { return {}; }
uint64_t dkImageLayoutGetSize(DkImageLayout const* obj) { return {}; }
void dkImageLayoutInitialize(DkImageLayout* obj, DkImageLayoutMaker const* maker) {}
DkMemBlock dkMemBlockCreate(DkMemBlockMaker const* maker) { return {}; }
void dkMemBlockDestroy(DkMemBlock obj) {}
void* dkMemBlockGetCpuAddr(DkMemBlock obj) { return {}; }
DkGpuAddr dkMemBlockGetGpuAddr(DkMemBlock obj) { return {}; }
uint32_t dkMemBlockGetSize(DkMemBlock obj) { return {}; }
int dkQueueAcquireImage(DkQueue obj, DkSwapchain swapchain) { return {}; }
DkQueue dkQueueCreate(DkQueueMaker const* maker) { return {}; }
void dkQueueDestroy(DkQueue obj) {}
void dkQueueFlush(DkQueue obj) {}
bool dkQueueIsInErrorState(DkQueue obj) { return {}; }
void dkQueuePresentImage(DkQueue obj, DkSwapchain swapchain, int imageSlot) {}
void dkQueueSignalFence(DkQueue obj, DkFence* fence, bool flush) {}
void dkQueueSubmitCommands(DkQueue obj, DkCmdList cmds) {}
void dkQueueWaitIdle(DkQueue obj) {}
void dkSamplerDescriptorInitialize(DkSamplerDescriptor* obj, DkSampler const* sampler) {}
void dkShaderInitialize(DkShader* obj, DkShaderMaker const* maker) {}
bool dkShaderIsValid(DkShader const* obj) { return {}; }
DkSwapchain dkSwapchainCreate(DkSwapchainMaker const* maker) { return {}; }
void dkSwapchainSetSwapInterval(DkSwapchain obj, uint32_t interval) {}
}