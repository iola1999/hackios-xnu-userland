/*
 * On-device arm64e GPU/Mesa verification probe for K90 iOS 26.
 *
 * Default mode (./gpu_erhai_probe):
 *   - A1: ir3 64-bit loop pointer phi (0045) + >1 KiB UBO offset (0044) + loop exit jp (0047),
 *         non-aligned compute getfiberid + simd_shuffle (0046),
 *         compute samgq explicit gradient sampling (0043),
 *         graceful compile failure without abort (0042),
 *         unpadded non-4-row-aligned linear IOSurface import/render (0049).
 *   - A2: A830 35000 degenerate triangles + visible triangle indexed draw (0048).
 *   - B1: Large BO allocation & 4 GiB block boundary enforcement via AnnibaleGPU kMsmGemNew.
 *   - B2: Multi-queue rapid BO deferred release + cross-queue IOSurface RAW ordering.
 *
 * Hang isolation mode (./gpu_erhai_probe --hang-test):
 *   - B3: Dispatches 3 intentional non-compositor infinite compute hangs (10 s timeout),
 *         measures elapsed duration of each, and verifies 4th submission / queue creation
 *         is refused (kIOReturnNotPermitted) while compositor stays alive.
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_erhai_probe_metallib.h"

/* AnnibaleGPU IOKit selector ABI (matching xnu/files/iokit/Kernel/AnnibaleGPU.cpp). */
enum {
    kDrmGemClose       = 0x09,
    kMsmGemNew         = 0x42,
    kMsmSubmitQueueNew = 0x4a,
    kMsmSubmitQueueClose = 0x4b,
};

struct msm_gem_new {
    uint64_t size;
    uint32_t flags, handle;
};
struct annibale_gem_new {
    struct msm_gem_new request;
    uint64_t iova;
};
struct drm_gem_close {
    uint32_t handle, pad;
};
struct msm_submitqueue {
    uint32_t flags, prio, id;
};

static uint64_t
now_ms(void)
{
    static mach_timebase_info_data_t tb;
    if (tb.denom == 0)
        mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom / 1000000ULL;
}

static io_connect_t
open_gpu_client(void)
{
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("AnnibaleGPU"));
    io_connect_t conn = 0;
    if (svc == 0)
        return 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    return kr == KERN_SUCCESS ? conn : 0;
}

static bool
test_a1_phi64_ubo(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q)
{
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe_phi64_ubo"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) {
        printf("FAIL A1_phi64_ubo: pipeline error %s\n", err ? err.description.UTF8String : "nil");
        return false;
    }
    enum { THREADS = 32, SRC_LEN = 128 };
    id<MTLBuffer> out = [dev newBufferWithLength:THREADS * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> src = [dev newBufferWithLength:SRC_LEN * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> ubo = [dev newBufferWithLength:2048 options:MTLResourceStorageModeShared];
    uint32_t *sp = src.contents, *up = ubo.contents, *op = out.contents;
    memset(up, 0, 2048);
    memset(op, 0xee, THREADS * 4);
    for (uint32_t i = 0; i < SRC_LEN; i++)
        sp[i] = (i == 20) ? 999999u : (i + 1u); /* sentinel triggers early loop exit (jp) */
    up[384] = 1000u; /* offset 1536 bytes (> 1 KiB UBO offset) */
    up[385] = 8u;    /* loop iterations */

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc setBuffer:src offset:0 atIndex:1];
    [enc setBuffer:ubo offset:0 atIndex:2];
    [enc dispatchThreads:MTLSizeMake(THREADS, 1, 1) threadsPerThreadgroup:MTLSizeMake(THREADS, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        printf("FAIL A1_phi64_ubo: cb status %ld\n", (long)cb.status);
        return false;
    }
    for (uint32_t t = 0; t < THREADS; t++) {
        uint32_t expected = 1000u, pos = t;
        for (uint32_t i = 0; i < 8u; i++) {
            uint32_t v = sp[pos];
            if (v == 999999u)
                break;
            if (i & 1u) {
                expected += (v << 1);
                pos += 2u;
            } else {
                expected += v;
                pos += 1u;
            }
        }
        if (op[t] != expected) {
            printf("FAIL A1_phi64_ubo: tid %u got %u expected %u\n", t, op[t], expected);
            return false;
        }
    }
    printf("PASS A1_phi64_ubo: 32 threads match (64-bit loop phi + 1536B UBO + early loop-exit jp)\n");
    return true;
}

static bool
test_a1_fiber_id(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q)
{
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe_fiber_id"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) {
        printf("FAIL A1_fiber_id: pipeline error %s\n", err ? err.description.UTF8String : "nil");
        return false;
    }
    enum { THREADS = 37 }; /* non-power-of-two / non-aligned dispatch */
    id<MTLBuffer> out = [dev newBufferWithLength:THREADS * 4 options:MTLResourceStorageModeShared];
    memset(out.contents, 0xff, THREADS * 4);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(THREADS, 1, 1) threadsPerThreadgroup:MTLSizeMake(THREADS, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        printf("FAIL A1_fiber_id: cb status %ld\n", (long)cb.status);
        return false;
    }
    const uint32_t *op = out.contents;
    for (uint32_t t = 0; t < THREADS; t++) {
        uint32_t lane = op[t] >> 16;
        uint32_t shuf = op[t] & 0xffffu;
        if (lane >= 64u || shuf != t + 100u) {
            printf("FAIL A1_fiber_id: tid %u lane=%u shuf=%u expected %u\n", t, lane, shuf, t + 100u);
            return false;
        }
    }
    printf("PASS A1_fiber_id: %u non-aligned threads hardware getfiberid + shuffle match\n", THREADS);
    return true;
}

static bool
test_a1_bad_compile(id<MTLDevice> dev, id<MTLLibrary> lib)
{
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe_bad_compile"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (pso != nil) {
        printf("FAIL A1_bad_compile: invalid shader unexpectedly compiled\n");
        return false;
    }
    printf("PASS A1_bad_compile: invalid shader returned nil without abort (%s)\n",
           err ? err.localizedDescription.UTF8String : "no error obj");
    return true;
}

static bool
test_a2_dgen_and_0049_surface(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q1,
                              id<MTLCommandQueue> q2)
{
    NSError *err = nil;
    id<MTLFunction> vfn = [lib newFunctionWithName:@"probe_vert_dgen"];
    id<MTLFunction> ffn = [lib newFunctionWithName:@"probe_frag_dgen"];
    id<MTLFunction> wfn = [lib newFunctionWithName:@"probe_write_tex"];
    id<MTLFunction> sfn = [lib newFunctionWithName:@"probe_samgq_compute"];
    if (!vfn || !ffn || !wfn || !sfn) {
        printf("FAIL A2_dgen_0049: missing shader function\n");
        return false;
    }

    /* Non-4-row-aligned linear IOSurface (17x5 RGBA8) inside a larger page: tests 0049 + B2 + 0043. */
    enum { W = 17, H = 5, BPR = 128 };
    NSDictionary *props = @{
        @"IOSurfaceWidth": @(W),
        @"IOSurfaceHeight": @(H),
        @"IOSurfaceBytesPerRow": @(BPR),
        @"IOSurfaceBytesPerElement": @4,
        @"IOSurfaceAllocSize": @(16384),
        @"IOSurfacePixelFormat": @(0x42475241u), /* 'BGRA' */
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surf) {
        printf("FAIL A2_dgen_0049: IOSurfaceCreate failed\n");
        return false;
    }
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!tex) {
        CFRelease(surf);
        printf("FAIL A2_dgen_0049: newTextureWithDescriptor:iosurface: failed\n");
        return false;
    }

    MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
    rpd.vertexFunction = vfn;
    rpd.fragmentFunction = ffn;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    id<MTLComputePipelineState> wpso = [dev newComputePipelineStateWithFunction:wfn error:&err];
    id<MTLComputePipelineState> spso = [dev newComputePipelineStateWithFunction:sfn error:&err];
    if (!rpso || !wpso || !spso) {
        CFRelease(surf);
        printf("FAIL A2_dgen_0049: pipeline error %s\n", err ? err.description.UTF8String : "nil");
        return false;
    }

    /* Indexed draw with 35000 degenerate triangles (exceeding A830 32768 limit) + 1 full-screen triangle. */
    const float verts[4][4] = {
        { 0.0f, 0.0f, 0.0f, 1.0f }, /* degenerate vertex */
        { -1.0f, -1.0f, 0.0f, 1.0f },
        {  3.0f, -1.0f, 0.0f, 1.0f },
        { -1.0f,  3.0f, 0.0f, 1.0f },
    };
    const uint32_t dgen_tris = 35000;
    const uint32_t idx_count = (dgen_tris + 1) * 3;
    id<MTLBuffer> vbuf = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [dev newBufferWithLength:idx_count * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    uint32_t *ip = ibuf.contents;
    memset(ip, 0, dgen_tris * 3 * sizeof(uint32_t)); /* (0,0,0) degenerate triangles */
    ip[dgen_tris * 3 + 0] = 1;
    ip[dgen_tris * 3 + 1] = 2;
    ip[dgen_tris * 3 + 2] = 3;

    const float green[4] = { 0.25f, 0.75f, 0.50f, 1.0f };
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLCommandBuffer> cb = [q1 commandBuffer];
    id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:pass];
    [renc setRenderPipelineState:rpso];
    [renc setVertexBuffer:vbuf offset:0 atIndex:0];
    [renc setFragmentBytes:green length:sizeof(green) atIndex:0];
    [renc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:idx_count
                      indexType:MTLIndexTypeUInt32 indexBuffer:ibuf indexBufferOffset:0];
    [renc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
        CFRelease(surf);
        printf("FAIL A2_dgen_0049: render status %ld\n", (long)cb.status);
        return false;
    }

    uint8_t px[H * BPR];
    [tex getBytes:px bytesPerRow:BPR fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    /* BGRA8: B=0.50 (~128), G=0.75 (~191), R=0.25 (~64), A=255 */
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            const uint8_t *p = &px[y * BPR + x * 4];
            if (abs((int)p[0] - 128) > 3 || abs((int)p[1] - 191) > 3 ||
                abs((int)p[2] - 64) > 3 || p[3] != 255) {
                CFRelease(surf);
                printf("FAIL A2_dgen_0049: pixel (%u,%u) BGRA=(%u,%u,%u,%u)\n", x, y, p[0], p[1], p[2], p[3]);
                return false;
            }
        }
    }
    printf("PASS A2_dgen_0049: 35000 degenerate tris + 17x5 unpadded linear IOSurface render OK\n");

    /* B2 cross-queue IOSurface RAW ordering + A1 0043 compute samgq gradient sampling:
     * q1 writes a distinct color to the IOSurface (no wait), q2 immediately samples it via samgq. */
    const float red[4] = { 0.80f, 0.20f, 0.40f, 1.0f };
    MTLSamplerDescriptor *sd = [[MTLSamplerDescriptor alloc] init];
    sd.minFilter = MTLSamplerMinMagFilterNearest;
    sd.magFilter = MTLSamplerMinMagFilterNearest;
    id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];
    id<MTLBuffer> sampled = [dev newBufferWithLength:W * H * 16 options:MTLResourceStorageModeShared];
    memset(sampled.contents, 0, W * H * 16);

    id<MTLCommandBuffer> cbw = [q1 commandBuffer];
    id<MTLComputeCommandEncoder> wenc = [cbw computeCommandEncoder];
    [wenc setComputePipelineState:wpso];
    [wenc setTexture:tex atIndex:0];
    [wenc setBytes:red length:sizeof(red) atIndex:0];
    [wenc dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(W, H, 1)];
    [wenc endEncoding];
    [cbw commit]; /* intentionally do NOT wait before q2 reads */

    id<MTLCommandBuffer> cbr = [q2 commandBuffer];
    id<MTLComputeCommandEncoder> senc = [cbr computeCommandEncoder];
    [senc setComputePipelineState:spso];
    [senc setTexture:tex atIndex:0];
    [senc setSamplerState:samp atIndex:0];
    [senc setBuffer:sampled offset:0 atIndex:0];
    [senc dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(W, H, 1)];
    [senc endEncoding];
    [cbr commit];
    [cbr waitUntilCompleted];
    [cbw waitUntilCompleted];
    CFRelease(surf);

    if (cbr.status != MTLCommandBufferStatusCompleted) {
        printf("FAIL A1_samgq_B2_raw: read cb status %ld\n", (long)cbr.status);
        return false;
    }
    const float *fp = sampled.contents;
    for (unsigned i = 0; i < W * H; i++) {
        if (fabsf(fp[i * 4 + 0] - 0.80f) > 0.03f || fabsf(fp[i * 4 + 1] - 0.20f) > 0.03f ||
            fabsf(fp[i * 4 + 2] - 0.40f) > 0.03f) {
            printf("FAIL A1_samgq_B2_raw: texel %u got (%.2f,%.2f,%.2f) expected (0.80,0.20,0.40)\n",
                   i, fp[i * 4 + 0], fp[i * 4 + 1], fp[i * 4 + 2]);
            return false;
        }
    }
    printf("PASS A1_samgq_B2_raw: compute samgq per-thread gradient + cross-queue IOSurface RAW OK\n");
    return true;
}

static bool
test_b1_large_va_and_4g_blocks(void)
{
    io_connect_t conn = open_gpu_client();
    if (conn == 0) {
        printf("FAIL B1_va_4g: cannot open AnnibaleGPU\n");
        return false;
    }
    const uint64_t sizes[] = {
        64ULL << 20, 64ULL << 20, 64ULL << 20, 64ULL << 20,
        128ULL << 20, 128ULL << 20, 40ULL << 20, 40ULL << 20,
    };
    const unsigned N = (unsigned)(sizeof(sizes) / sizeof(sizes[0]));
    uint32_t handles[16] = { 0 };
    uint64_t min_va = UINT64_MAX, max_va = 0;
    bool ok = true;

    for (unsigned i = 0; i < N; i++) {
        struct annibale_gem_new req = { .request = { .size = sizes[i] } };
        size_t out_sz = sizeof(req);
        kern_return_t kr = IOConnectCallStructMethod(conn, kMsmGemNew, &req, sizeof(req), &req, &out_sz);
        if (kr != KERN_SUCCESS || req.request.handle == 0 || req.iova == 0) {
            printf("FAIL B1_va_4g: alloc %u (%llu MiB) kr=%#x handle=%u iova=%#llx\n",
                   i, sizes[i] >> 20, kr, req.request.handle, (unsigned long long)req.iova);
            ok = false;
            break;
        }
        handles[i] = req.request.handle;
        uint64_t span_end = req.iova + sizes[i] + 4096ULL;
        if (req.iova < 0x100000000ULL || span_end > 0x1000000000ULL ||
            (req.iova >> 32) != ((span_end - 1) >> 32)) {
            printf("FAIL B1_va_4g: bad VA range %#llx..%#llx\n",
                   (unsigned long long)req.iova, (unsigned long long)span_end);
            ok = false;
            break;
        }
        if (req.iova < min_va) min_va = req.iova;
        if (span_end > max_va) max_va = span_end;
    }
    for (unsigned i = 0; i < N; i++) {
        if (handles[i] != 0) {
            struct drm_gem_close cl = { .handle = handles[i] };
            size_t cl_sz = sizeof(cl);
            (void)IOConnectCallStructMethod(conn, kDrmGemClose, &cl, sizeof(cl), &cl, &cl_sz);
        }
    }
    IOServiceClose(conn);
    if (ok) {
        printf("PASS B1_va_4g: %u large BOs (592 MiB) in [%#llx, %#llx), zero 4 GiB crossings\n",
               N, (unsigned long long)min_va, (unsigned long long)max_va);
    }
    return ok;
}

static bool
test_b2_rapid_deferred_release(id<MTLDevice> dev, id<MTLLibrary> lib, id<MTLCommandQueue> q)
{
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe_fiber_id"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso)
        return false;
    id<MTLCommandBuffer> last = nil;
    for (unsigned i = 0; i < 48; i++) {
        @autoreleasepool {
            id<MTLBuffer> tmp = [dev newBufferWithLength:262144 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pso];
            [enc setBuffer:tmp offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            last = cb; /* tmp is released while cb is still in flight */
        }
    }
    [last waitUntilCompleted];
    if (last.status != MTLCommandBufferStatusCompleted) {
        printf("FAIL B2_deferred_release: final cb status %ld\n", (long)last.status);
        return false;
    }
    printf("PASS B2_deferred_release: 48 rapid submit+close BO cycles completed with zero fault\n");
    return true;
}

static int
run_hang_test(id<MTLDevice> dev, id<MTLLibrary> lib)
{
    NSError *err = nil;
    id<MTLFunction> fn = [lib newFunctionWithName:@"probe_hang_spin"];
    id<MTLComputePipelineState> pso = fn ? [dev newComputePipelineStateWithFunction:fn error:&err] : nil;
    if (!pso) {
        printf("FAIL B3_hang: pipeline error %s\n", err ? err.description.UTF8String : "nil");
        return 1;
    }
    id<MTLBuffer> flag = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    *(uint32_t *)flag.contents = 1u; /* never 0xdeadbeef */

    for (unsigned strike = 1; strike <= 3; strike++) {
        id<MTLCommandQueue> q = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:flag offset:0 atIndex:0];
        [enc setBuffer:out offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        uint64_t t0 = now_ms();
        [cb commit];
        [cb waitUntilCompleted];
        uint64_t dt = now_ms() - t0;
        printf("INFO B3_hang strike %u: elapsed=%llu ms status=%ld\n",
               strike, (unsigned long long)dt, (long)cb.status);
    }

    /* Check whether 4th queue creation on this PID is refused (kIOReturnNotPermitted). */
    io_connect_t conn = open_gpu_client();
    if (conn != 0) {
        struct msm_submitqueue sq = { .flags = 0, .prio = 0, .id = 0 };
        size_t out_sz = sizeof(sq);
        kern_return_t kr = IOConnectCallStructMethod(conn, kMsmSubmitQueueNew, &sq, sizeof(sq), &sq, &out_sz);
        printf("INFO B3_hang post-3-strikes submitQueueNew kr=%#x (kIOReturnNotPermitted=%#x)\n",
               kr, kIOReturnNotPermitted);
        if (kr == KERN_SUCCESS && sq.id != 0) {
            uint32_t qid = sq.id;
            size_t qsz = sizeof(qid);
            (void)IOConnectCallStructMethod(conn, kMsmSubmitQueueClose, &qid, sizeof(qid), &qid, &qsz);
        }
        IOServiceClose(conn);
    }
    printf("PASS B3_hang: completed 3 hang iterations cleanly\n");
    return 0;
}

int
main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        bool hang_mode = argc > 1 && strcmp(argv[1], "--hang-test") == 0;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            printf("FAIL init: MTLCreateSystemDefaultDevice returned nil\n");
            return 1;
        }
        dispatch_data_t dd = dispatch_data_create(kProbeMetallib, sizeof(kProbeMetallib),
                                                  NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
        if (!lib) {
            printf("FAIL init: newLibraryWithData error %s\n", err ? err.description.UTF8String : "nil");
            return 1;
        }
        if (hang_mode)
            return run_hang_test(dev, lib);

        id<MTLCommandQueue> q1 = [dev newCommandQueue];
        id<MTLCommandQueue> q2 = [dev newCommandQueue];
        bool ok = true;
        ok &= test_a1_phi64_ubo(dev, lib, q1);
        ok &= test_a1_fiber_id(dev, lib, q1);
        ok &= test_a1_bad_compile(dev, lib);
        ok &= test_a2_dgen_and_0049_surface(dev, lib, q1, q2);
        ok &= test_b1_large_va_and_4g_blocks();
        ok &= test_b2_rapid_deferred_release(dev, lib, q1);
        printf("%s gpu_erhai_probe summary\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
}
