// GPU equivalence check. Both paths read the same padded NV12 planes. Only
// this diagnostic reads back the two outputs, never the realtime graph.
#include "veyra/pipeline/GpuPassUtils.h"
#include "veyra/gfx/CommandSlotRing.h"
#include "veyra/gfx/D3D12DeviceContext.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <stdexcept>

using namespace veyra;
using namespace veyra::pipeline;

namespace {
constexpr DXGI_FORMAT kByte = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kHalf = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr UINT pitch(UINT bytes) { return (bytes + 255u) & ~255u; }
float bits(UINT v) { return std::bit_cast<float>(v); }

void require(bool ok, const char* reason)
{
    if (!ok) throw std::runtime_error(reason);
}

struct Fixture {
    gfx::D3D12DeviceContext ctx;
    gfx::CommandSlotRing ring;
    Status status = Status::Ok;
    DescriptorStager stager;
    ComputePass input, output, fused;
    StateTracker tracker;
    ComPtr<ID3D12Resource> luma, uv, linear, reference, result[2], readback;
    UINT w, h, slot{}, parity{};

    ID3D12GraphicsCommandList* begin()
    {
        auto* list = ring.acquireNext(slot, status);
        require(list != nullptr, "acquire");
        return list;
    }

    void finish()
    {
        require(ring.submitAndSignal(slot) && ring.waitIdle(), "submit or fence");
    }

    ComPtr<ID3D12Resource> plane(UINT width, UINT height, UINT channels, std::mt19937& random)
    {
        const UINT row = pitch(width * channels);
        const auto fmt = channels == 1 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;
        auto tex = makeTexture(ctx.device(), width, height, fmt, false);
        auto upload = makeUploadBuffer(ctx.device(), UINT64(row) * height);
        void* ptr = nullptr;
        D3D12_RANGE empty{};
        require(tex && upload && SUCCEEDED(upload->Map(0, &empty, &ptr)), "allocate plane");
        for (UINT y = 0; y < height; ++y) {
            auto* line = static_cast<uint8_t*>(ptr) + size_t(y) * row;
            for (UINT x = 0; x < width * channels; ++x)
                line[x] = y < 4 ? uint8_t(channels == 1 ? x : 128) : uint8_t(random());
        }
        upload->Unmap(0, nullptr);
        auto* list = begin();
        tracker.transition(list, tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        dst.pResource = tex.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = {fmt, width, height, 1, row};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        tracker.transition(list, tex.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        finish();
        return tex;
    }

    void init(UINT width, UINT height)
    {
        w = width;
        h = height;
        gfx::DeviceContextDesc desc;
        require(ctx.initialize(desc, status), "device");
        auto* dev = ctx.device();
        require(ring.initialize(dev, ctx.directQueue(), ctx.fence(), ctx.fenceEvent(), 2, status), "ring");
        require(stager.initialize(dev, 16), "staging");
        std::vector<uint8_t> shader;
        require(input.loadShader("YuvToLinearRgb.dxil", shader) && input.create(dev, shader, 15, 2, 1, 60, 7), "ingress");
        require(output.loadShader("ScaleBlit.dxil", shader) && output.create(dev, shader, 2, 1), "encode");
        require(fused.loadShader("CaptureSdr.dxil", shader) && fused.create(dev, shader, 4, 2), "fused");
        std::mt19937 random(0x18a72);
        luma = plane(w + 2, h + 2, 1, random);
        uv = plane((w + 1) / 2 + 3, (h + 1) / 2 + 1, 2, random);
        linear = makeTexture(dev, w, h, kHalf, true);
        reference = makeTexture(dev, w, h, kByte, true);
        for (auto& target : result) target = makeTexture(dev, w, h, kByte, true);
        require(linear && reference && result[0] && result[1], "working textures");
        for (const auto* pass : {&input, &fused}) {
            stager.stageSrv(luma.Get(), nullptr, pass->heap.Get(), 0);
            stager.stageSrv(uv.Get(), nullptr, pass->heap.Get(), 1);
        }
        for (UINT i = 8; i <= 14; ++i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC nullView{};
            nullView.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            nullView.ViewDimension = i == 11 ? D3D12_SRV_DIMENSION_TEXTURE3D : D3D12_SRV_DIMENSION_TEXTURE2D;
            if (i == 11) nullView.Texture3D.MipLevels = 1;
            else nullView.Texture2D.MipLevels = 1;
            nullView.Format = i == 12 ? DXGI_FORMAT_R16_UINT : i == 13 ? DXGI_FORMAT_R16G16_UINT : kHalf;
            stager.stageSrv(nullptr, &nullView, input.heap.Get(), i);
        }
        makeUav(dev, linear.Get(), kHalf, cpuHandleOf(input, 2));
        stager.stageSrv(linear.Get(), nullptr, output.heap.Get(), 0);
        makeUav(dev, reference.Get(), kByte, cpuHandleOf(output, 1));
        for (UINT i = 0; i < 2; ++i)
            makeUav(dev, result[i].Get(), kByte, cpuHandleOf(fused, 2 + i));
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 2 * readbackStride();
        bd.Height = bd.SampleDesc.Count = 1;
        bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        require(SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))), "readback");
    }

    void draw(ID3D12GraphicsCommandList* list, const float* color, bool direct)
    {
        auto* dest = direct ? result[parity].Get() : reference.Get();
        tracker.transition(list, dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        auto& pass = direct ? fused : input;
        if (!direct) tracker.transition(list, linear.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        pass.bind(list, color, gpuHandleOf(pass, 0).ptr, gpuHandleOf(pass, direct ? 2 + parity : 2).ptr,
                  direct ? 0 : gpuHandleOf(pass, 8).ptr);
        list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
        if (!direct) {
            tracker.transition(list, linear.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            const float encode[8] = {bits(w), bits(h), bits(w), bits(h), 1, 0, 0, 0};
            output.bind(list, encode, gpuHandleOf(output, 0).ptr, gpuHandleOf(output, 1).ptr);
            list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
        }
        tracker.transition(list, dest, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }

    size_t readbackStride() const
    {
        const size_t alignment = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
        return (size_t(pitch(4 * w)) * h + alignment - 1) & ~(alignment - 1);
    }

    bool compare(UINT range, UINT matrix, UINT chroma)
    {
        const float c[60] = {float(range), float(matrix), 1, 0, bits(w), bits(h), 0, bits(chroma)};
        const UINT stride = pitch(4 * w);
        const size_t span = readbackStride();
        auto* list = begin();
        for (bool direct : {false, true}) {
            draw(list, c, direct);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = direct ? result[parity].Get() : reference.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource = readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Offset = direct ? span : 0;
            dst.PlacedFootprint.Footprint = {kByte, w, h, 1, stride};
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        finish();
        D3D12_RANGE read{0, span * 2}, empty{};
        void* data = nullptr;
        require(SUCCEEDED(readback->Map(0, &read, &data)), "map");
        size_t different = 0;
        int worst = 0;
        bool valid = true;
        for (UINT y = 0; y < h; ++y) {
            const auto* row = static_cast<const uint8_t*>(data) + size_t(y) * stride;
            for (UINT x = 0; x < 4 * w; ++x) {
                const int delta = std::abs(int(row[x]) - int(row[span + x]));
                different += delta != 0;
                worst = std::max(worst, delta);
                if (x % 4 == 3) valid &= row[x] == 255 && row[span + x] == 255;
                else if (range == 0 && y == 0) valid &= row[span + x] == uint8_t(x / 4);
            }
        }
        readback->Unmap(0, &empty);
        parity ^= 1u;
        if (different || !valid || w >= 1920)
            std::printf("%ux%u range=%u matrix=%u chroma=%u differing=%zu max=%d valid=%d\n",
                        w, h, range, matrix, chroma, different, worst, int(valid));
        return different == 0 && valid;
    }

    void measure()
    {
        const float c[60] = {0, 0, 1, 0, bits(w), bits(h), 0, bits(1)};
        constexpr int frames = 12;
        for (bool direct : {false, true, true, false}) {
            auto* list = begin();
            for (int i = 0; i < frames; ++i) draw(list, c, direct);
            const auto start = std::chrono::steady_clock::now();
            finish();
            const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
            std::printf("Batch submit to fence %s %.4f ms/frame\n", direct ? "fused" : "original", ms.count() / frames);
        }
    }
};
} // namespace

int main()
{
    try {
        bool ok = true;
        {
            Fixture f;
            f.init(257, 133);
            for (UINT range : {0u, 1u, 2u})
                for (UINT matrix : {0u, 1u})
                    for (UINT location = 0; location <= 6; ++location)
                        ok &= f.compare(range, matrix, location);
        }
        {
            Fixture f;
            f.init(3840, 2160);
            for (UINT range : {0u, 1u, 2u})
                for (UINT matrix : {0u, 1u})
                    for (UINT location : {0u, 1u, 2u})
                        ok &= f.compare(range, matrix, location);
            f.measure();
        }
        std::printf("%s 60 NV12 SDR comparisons\n", ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "GPU check failed: %s\n", e.what());
        return 2;
    }
}
