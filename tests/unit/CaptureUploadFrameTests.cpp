#include "veyra/pipeline/CaptureUploadFrame.h"
#include <dxgi1_6.h>
#include <climits>
#include <cstdio>
#include <memory>

using namespace veyra::pipeline;
using Microsoft::WRL::ComPtr;

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (false)

int main() {
    // Use an unsignalled WARP fence. No real capture device or window is required.
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> warp;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    CHECK(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    CHECK(SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp))));
    CHECK(SUCCEEDED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    CHECK(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
    AVFrame ordinary{};
    CHECK(selectCaptureUploadTarget(ordinary) && useCaptureUploadCpuPlanes(ordinary));

    uint64_t ticket = 0;
    for (auto format : {AV_PIX_FMT_NV12, AV_PIX_FMT_YUYV422}) {
        using Frame = std::unique_ptr<AVFrame, void(*)(AVFrame*)>;
        Frame frame(allocCaptureUploadFrame(device.Get(), format, 64, 36), [](AVFrame* p){ av_frame_free(&p); });
        CHECK(frame && selectCaptureUploadTarget(*frame));
        auto* info = captureUploadFrame(frame.get());
        CHECK(info && info->direct && !info->cpu);
        auto* y = frame->data[0];
        auto* uv = frame->data[1];
        y[0] = 19;
        if (uv) uv[0] = 53;
        info->proxyValid = info->pictureValid = true;
        info->contentPictureId = 42;
        info->gpuRead(fence.Get(), ++ticket);

        // This test runs in its own process. Limit FFmpeg allocations only during
        // the two calls under test, without exhausting host or device memory.
        av_max_alloc(1);
        const bool canWrite = selectCaptureUploadTarget(*frame);
        const bool canScale = useCaptureUploadCpuPlanes(*frame);
        av_max_alloc(INT_MAX);
        if (canWrite || canScale) frame->data[0][0] = 255;
        CHECK(y[0] == 19 && (!uv || uv[0] == 53));
        CHECK(!canWrite && !canScale && !info->cpu && !info->fallbacks);
        CHECK(frame->data[0] == y && frame->data[1] == uv);
        CHECK(info->direct && info->proxyValid && info->pictureValid && info->contentPictureId == 42);

        CHECK(selectCaptureUploadTarget(*frame));
        CHECK(!info->direct && info->cpu && info->fallbacks == 1);
        CHECK(!info->proxyValid && !info->pictureValid);
        CHECK(frame->data[0] == info->cpu && frame->data[0] != y);
        CHECK(frame->data[1] == (uv ? info->cpu + info->chromaOffset : nullptr));
        frame->data[0][0] = 63;
        if (uv) frame->data[1][0] = 70;
        CHECK(y[0] == 19 && (!uv || uv[0] == 53));

        CHECK(SUCCEEDED(fence->Signal(ticket)));
        CHECK(selectCaptureUploadTarget(*frame) && info->direct);
        CHECK(frame->data[0] == y && frame->data[1] == uv);
        CHECK(useCaptureUploadCpuPlanes(*frame) && !info->direct && !info->contentPictureId);
        CHECK(frame->data[0][0] == 63 && (!uv || frame->data[1][0] == 70));
    }
    std::puts("PASS upload protection, fallback and recovery for NV12 and YUY2");
    return 0;
}
