#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <string.h>

#include "accl.h"
#include "mtl_idct.h"
#include "mtl_idct.metal.h"

/* The Metal backend.  Everything that can be made once is made in
 * metal_init(): the device, the queue, the pipeline and a shared buffer.  On
 * Apple GPUs the memory is unified, so a MTLStorageModeShared buffer is the
 * same pages for the CPU and the GPU - the coefficients are copied into it
 * and read back with plain memcpy, with no staging buffer and no blit.
 *
 * The shader is compiled from source at init.  That needs no Xcode (the
 * command line tools ship no `metal` compiler) and the system caches the
 * result, so only the very first run on a machine pays for the compile. */

static id<MTLDevice> mtl_device;
static id<MTLCommandQueue> mtl_queue;
static id<MTLComputePipelineState> mtl_pipeline;
static id<MTLBuffer> mtl_blocks;   /* grows to the largest batch seen */
static size_t mtl_capacity;        /* in blocks */
static int mtl_ready;
static int mtl_registered;         /* a TAILQ entry can be inserted only once */

#define BLOCK_BYTES (16 * sizeof(int16_t))

static int
metal_reserve(size_t nblocks)
{
    if (nblocks <= mtl_capacity) {
        return 0;
    }
    size_t want = mtl_capacity ? mtl_capacity : 64;
    while (want < nblocks) {
        if (want > SIZE_MAX / 2 / BLOCK_BYTES) {
            return -1;
        }
        want *= 2;
    }
    if (want * BLOCK_BYTES > mtl_device.maxBufferLength) {
        return -1;
    }
    id<MTLBuffer> b = [mtl_device newBufferWithLength:want * BLOCK_BYTES
                                              options:MTLResourceStorageModeShared |
                                                      MTLResourceHazardTrackingModeUntracked];
    if (b == nil) {
        return -1;
    }
    mtl_blocks = b;
    mtl_capacity = want;
    return 0;
}

int
metal_idct_4x4_batch(int16_t *blocks, size_t nblocks)
{
    if (!mtl_ready) {
        return -1;
    }
    if (nblocks == 0) {
        return 0;
    }
    if (nblocks > UINT32_MAX || metal_reserve(nblocks)) {
        return -1;
    }

    int ret = -1;
    /* the command buffer and encoder are autoreleased, and a C caller has no
     * pool of its own to drain them */
    @autoreleasepool {
        memcpy(mtl_blocks.contents, blocks, nblocks * BLOCK_BYTES);

        id<MTLCommandBuffer> cb = [mtl_queue commandBufferWithUnretainedReferences];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        uint32_t n = (uint32_t)nblocks;
        [enc setComputePipelineState:mtl_pipeline];
        [enc setBuffer:mtl_blocks offset:0 atIndex:0];
        [enc setBytes:&n length:sizeof(n) atIndex:1];

        /* whole threadgroups, the kernel drops the threads past the end */
        NSUInteger width = mtl_pipeline.threadExecutionWidth;
        NSUInteger per_group = mtl_pipeline.maxTotalThreadsPerThreadgroup;
        if (per_group > 256) {
            per_group = 256;
        }
        per_group -= per_group % width;
        if (per_group == 0) {
            per_group = width;
        }
        NSUInteger groups = (nblocks + per_group - 1) / per_group;
        [enc dispatchThreadgroups:MTLSizeMake(groups, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(per_group, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];

        if (cb.status == MTLCommandBufferStatusCompleted) {
            memcpy(blocks, mtl_blocks.contents, nblocks * BLOCK_BYTES);
            ret = 0;
        }
    }
    return ret;
}

/* The accl slot transforms one block.  A round trip through the GPU costs far
 * more than the CPU spends on 16 coefficients, so this is here for parity with
 * the other backends; real work goes through metal_idct_4x4_batch(). */
static void
metal_idct_4x4(int16_t *in, int bitdepth)
{
    (void)bitdepth;
    metal_idct_4x4_batch(in, 1);
}

static struct accl_ops metal_accl = {
    .idct_4x4 = metal_idct_4x4,
    .type = GPU_TYPE_METAL,
};

void
metal_init(void)
{
    if (mtl_ready) {
        return;
    }
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (dev == nil) {
            fprintf(stderr, "metal: no device\n");
            return;
        }
        NSString *src = [[NSString alloc] initWithBytes:mtl_idct_metal
                                                 length:mtl_idct_metal_len
                                               encoding:NSUTF8StringEncoding];
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src
                                               options:[MTLCompileOptions new]
                                                 error:&err];
        if (lib == nil) {
            fprintf(stderr, "metal: shader compile failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
            return;
        }
        id<MTLFunction> fn = [lib newFunctionWithName:@"idct_4x4"];
        if (fn == nil) {
            fprintf(stderr, "metal: no idct_4x4 kernel\n");
            return;
        }
        id<MTLComputePipelineState> pipe =
            [dev newComputePipelineStateWithFunction:fn error:&err];
        if (pipe == nil) {
            fprintf(stderr, "metal: pipeline failed: %s\n",
                    err ? err.localizedDescription.UTF8String : "unknown");
            return;
        }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (queue == nil) {
            fprintf(stderr, "metal: no command queue\n");
            return;
        }
        mtl_device = dev;
        mtl_pipeline = pipe;
        mtl_queue = queue;
        if (metal_reserve(64)) {
            fprintf(stderr, "metal: no buffer\n");
            metal_uninit();
            return;
        }
    }
    mtl_ready = 1;
    if (!mtl_registered) {
        mtl_registered = 1;
        accl_ops_register(&metal_accl);
    }
}

void
metal_uninit(void)
{
    /* the ops stay on the accl list like the other GPU backends' do; with
     * mtl_ready cleared a stale call through them is a no-op */
    mtl_ready = 0;
    mtl_blocks = nil;
    mtl_capacity = 0;
    mtl_pipeline = nil;
    mtl_queue = nil;
    mtl_device = nil;
}
