// Test tool: drives an upscaler plugin (ours or the original PDPerfPlugin.dll) with a made-up moving
// scene, the way REFramework's TemporalUpscaler would, and saves what comes out.
//
//   harness run <plugin.dll> <out.raw> [--method 0|1|2] [--quality 0..3] [--native] [--frames N]
//                                      [--jitter-sign 1|-1] [--preset N]
//   harness compare <a.raw> <b.raw>
//
// "run" prints how close the result is to a clean high-resolution render of the same scene.
// "compare" prints how close two results are to each other.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#define PLUGIN_API extern "C"
#include "../src/interface.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t k_display_w = 1920;
constexpr uint32_t k_display_h = 1080;

struct Options {
    std::wstring plugin{};
    std::string out{};
    int method{0};
    int quality{1};
    bool native{false};
    int frames{64};
    float jitter_sign{1.0f};
    float motion_sign{1.0f}; // -1 hands over motion vectors pointing the wrong way, to prove the test notices
    int recreate_every{0};   // release and create the feature again every N frames, as a settings change does
    bool float_color{false}; // hand over a 16-bit float colour buffer with values above 1
    bool game_formats{false}; // the texture formats Street Fighter 6 hands over: BGRA8 colour, RGBA16 SNORM motion vectors
    int reset_every{0};       // ask for a history reset every N frames, as the host does after a gap
    bool sharpening{false};   // create the feature with sharpening on, as the host does by default
    bool no_release{false};   // exit without releasing the feature, as a game does
    bool impossible_size{false}; // claim a render size larger than the output, which no upscaler accepts
    int preset{11}; // K, so both plugins run the same DLSS model
};

struct ScenePoint {
    float r, g, b;
    float depth;      // inverted: nearer is larger
    float mv_u, mv_v; // where this point was last frame minus where it is now, in screen fractions
};

// A still, finely detailed background with a striped disc moving across it.
ScenePoint scene(float u, float v, int frame) {
    constexpr float aspect = (float)k_display_w / (float)k_display_h;
    constexpr float vel_u = 0.0040f;
    constexpr float vel_v = 0.0015f;

    const float cu = 0.25f + vel_u * (float)frame;
    const float cv = 0.35f + vel_v * (float)frame;
    const float du = (u - cu) * aspect;
    const float dv = v - cv;

    if (du * du + dv * dv < 0.14f * 0.14f) {
        const float stripes = 0.5f + 0.5f * std::sin((du * 0.8f + dv) * 520.0f);
        return {0.9f * stripes + 0.05f, 0.35f + 0.4f * stripes, 0.15f, 0.6f, -vel_u, -vel_v};
    }

    const float bu = (u - 0.5f) * aspect;
    const float bv = v - 0.5f;
    const float rings = 0.5f + 0.5f * std::cos((bu * bu + bv * bv) * 1400.0f);
    const float checker = (((int)std::floor(u * 240.0f) + (int)std::floor(v * 135.0f)) & 1) ? 1.0f : 0.0f;
    const float lines = std::fmod(u * 330.0f + v * 47.0f, 1.0f) < 0.18f ? 1.0f : 0.0f;
    return {0.15f + 0.7f * rings, 0.2f + 0.5f * checker, 0.25f + 0.6f * lines, 0.1f, 0.0f, 0.0f};
}

uint8_t to_byte(float value) {
    return (uint8_t)std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f);
}

void fail(const char* what, HRESULT hr = S_OK) {
    std::printf("FAILED: %s (0x%08x)\n", what, (unsigned)hr);
    std::exit(1);
}

struct Gpu {
    ComPtr<ID3D12Device> device{};
    ComPtr<ID3D12CommandQueue> queue{};
    ComPtr<ID3D12CommandAllocator> allocator{};
    ComPtr<ID3D12GraphicsCommandList> list{};
    ComPtr<ID3D12Fence> fence{};
    uint64_t fence_value{0};
    HANDLE event{nullptr};

    void init() {
        ComPtr<IDXGIFactory6> factory{};
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) fail("CreateDXGIFactory1");

        ComPtr<IDXGIAdapter1> adapter{};
        if (FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)))) fail("no graphics adapter");

        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        std::printf("Graphics card: %ls\n", desc.Description);

        auto hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
        if (FAILED(hr)) fail("D3D12CreateDevice", hr);

        D3D12_COMMAND_QUEUE_DESC queue_desc{};
        queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)))) fail("CreateCommandQueue");
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)))) fail("CreateCommandAllocator");
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) fail("CreateCommandList");
        list->Close();
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) fail("CreateFence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    void begin() {
        allocator->Reset();
        list->Reset(allocator.Get(), nullptr);
    }

    void run() {
        list->Close();
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
    }

    // Also waits for whatever the plugin submitted before this point: it uses the same queue.
    void wait() {
        queue->Signal(fence.Get(), ++fence_value);
        fence->SetEventOnCompletion(fence_value, event);
        WaitForSingleObject(event, INFINITE);
    }

    void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        list->ResourceBarrier(1, &barrier);
    }
};

constexpr D3D12_RESOURCE_STATES k_readable = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

// A texture the test fills from the CPU every frame, standing in for one of the game's buffers.
struct InputTexture {
    ComPtr<ID3D12Resource> texture{};
    ComPtr<ID3D12Resource> upload{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint8_t* mapped{nullptr};

    void init(Gpu& gpu, uint32_t w, uint32_t h, DXGI_FORMAT format) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;

        if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, k_readable, nullptr, IID_PPV_ARGS(&texture)))) fail("input texture");

        uint64_t bytes = 0;
        gpu.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);

        D3D12_HEAP_PROPERTIES upload_heap{};
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (FAILED(gpu.device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) fail("upload buffer");
        upload->Map(0, nullptr, (void**)&mapped);
    }

    uint8_t* row(uint32_t y) {
        return mapped + footprint.Offset + (uint64_t)y * footprint.Footprint.RowPitch;
    }

    void copy(Gpu& gpu) {
        gpu.transition(texture.Get(), k_readable, D3D12_RESOURCE_STATE_COPY_DEST);

        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = texture.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;

        gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        gpu.transition(texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, k_readable);
    }
};

// Half-float encoding for the motion vector texture (values here are small and finite).
uint16_t to_half(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exponent = (int32_t)((bits >> 23) & 0xFF) - 127 + 15;
    const uint32_t mantissa = bits & 0x7FFFFFu;

    if (exponent <= 0) return (uint16_t)sign;
    if (exponent >= 31) return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | ((uint32_t)exponent << 10) | (mantissa >> 13));
}

std::vector<uint8_t> read_raw(const char* path) {
    std::vector<uint8_t> data(k_display_w * k_display_h * 4);
    FILE* file = nullptr;
    if (fopen_s(&file, path, "rb") != 0 || file == nullptr) fail("could not open a .raw file");
    if (std::fread(data.data(), 1, data.size(), file) != data.size()) fail("a .raw file has the wrong size");
    std::fclose(file);
    return data;
}

// Peak signal-to-noise ratio over the colour channels. Higher is closer; identical images print 99.
double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int* max_diff = nullptr) {
    double sum = 0.0;
    int worst = 0;

    for (size_t i = 0; i < a.size(); ++i) {
        if ((i & 3) == 3) continue;
        const int d = (int)a[i] - (int)b[i];
        sum += (double)d * d;
        worst = std::max(worst, std::abs(d));
    }

    if (max_diff != nullptr) *max_diff = worst;
    const double mse = sum / ((double)a.size() * 0.75);
    return mse <= 0.0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

int run(const Options& opt) {
    const auto module = LoadLibraryW(opt.plugin.c_str());
    if (module == nullptr) fail("could not load the plugin DLL", HRESULT_FROM_WIN32(GetLastError()));

#define IMPORT(name) const auto name##_fn = (decltype(&name))GetProcAddress(module, #name); if (name##_fn == nullptr) fail("plugin has no " #name)
    IMPORT(SetupDirectX);
    IMPORT(InitUpscaler);
    IMPORT(EvaluateUpscaler);
    IMPORT(ReleaseUpscaleFeature);
    IMPORT(SetMotionScaleX);
    IMPORT(SetMotionScaleY);
    IMPORT(GetRenderWidth);
    IMPORT(GetRenderHeight);
    IMPORT(GetJitterPhaseCount);
    IMPORT(GetJitterOffset);
    IMPORT(InitLogDelegate);
    IMPORT(IsUpscaleMethodAvailable);
    IMPORT(GetUpscaleMethodName);
#undef IMPORT
    const auto set_preset = (decltype(&SetDLSSPreset))GetProcAddress(module, "SetDLSSPreset");

    InitLogDelegate_fn([](char* message, int) { std::printf("  plugin: %s\n", message); });

    // The host asks this before it has a graphics device, so the test does too.
    for (int i = 0; i < 3; ++i) {
        const auto name = GetUpscaleMethodName_fn(i);
        std::printf("Method %d (%s): %s\n", i, name != nullptr ? name : "?", IsUpscaleMethodAvailable_fn(i) ? "available" : "not available");
    }

    if (!IsUpscaleMethodAvailable_fn(opt.method)) fail("the chosen method is not available");

    Gpu gpu{};
    gpu.init();

    constexpr int api_d3d12 = 1;
    SetupDirectX_fn(gpu.queue.Get(), api_d3d12);

    constexpr int id = 1;
    InitParams init{};
    init.id = id;
    init.upscaleMethod = opt.method;
    init.qualityLevel = opt.quality;
    init.displaySizeX = (int)k_display_w;
    init.displaySizeY = (int)k_display_h;
    init.format = (int)DXGI_FORMAT_R8G8B8A8_UNORM;
    init.isContentHDR = false;
    init.depthInverted = true;
    init.YAxisInverted = false;
    init.motionVetorsJittered = false;
    init.enableSharpening = opt.sharpening;
    init.enableAutoExposure = false;

    auto output = (ID3D12Resource*)InitUpscaler_fn(&init);
    if (output == nullptr) fail("InitUpscaler returned nothing");

    // The original plugin only has a DLSS backend to give the preset to after the first init,
    // and needs the feature made again to pick it up. Do the same for both plugins.
    if (opt.method == 0 && set_preset != nullptr && opt.preset != 0) {
        for (const auto quality : {0, 1, 2, 3, 5}) set_preset(quality, opt.preset);
        gpu.wait();
        ReleaseUpscaleFeature_fn(id);
        output = (ID3D12Resource*)InitUpscaler_fn(&init);
        if (output == nullptr) fail("InitUpscaler returned nothing the second time");
    }

    // REFramework renders one pixel short of the output size for "Use Native Res (DLAA)".
    const uint32_t render_w = opt.native ? k_display_w - 1 : (uint32_t)GetRenderWidth_fn(id);
    const uint32_t render_h = opt.native ? k_display_h - 1 : (uint32_t)GetRenderHeight_fn(id);
    std::printf("Render size %ux%u, output %ux%u\n", render_w, render_h, k_display_w, k_display_h);
    if (render_w == 0 || render_h == 0) fail("the plugin reported no render size");

    const float motion_scale_x = (float)render_w / 2.0f;
    const float motion_scale_y = -1.0f * ((float)render_h / 2.0f);
    SetMotionScaleX_fn(id, motion_scale_x);
    SetMotionScaleY_fn(id, motion_scale_y);

    InputTexture color{}, depth{}, motion{};
    color.init(gpu, render_w, render_h,
        opt.float_color ? DXGI_FORMAT_R16G16B16A16_FLOAT : opt.game_formats ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM);
    depth.init(gpu, render_w, render_h, DXGI_FORMAT_R32_FLOAT);
    motion.init(gpu, render_w, render_h, opt.game_formats ? DXGI_FORMAT_R16G16B16A16_SNORM : DXGI_FORMAT_R16G16_FLOAT);

    const int phase = GetJitterPhaseCount_fn(id);
    std::printf("Jitter phase count %d\n", phase);

    for (int frame = 0; frame < opt.frames; ++frame) {
        if (opt.recreate_every > 0 && frame > 0 && frame % opt.recreate_every == 0) {
            ReleaseUpscaleFeature_fn(id);
            output = (ID3D12Resource*)InitUpscaler_fn(&init);
            if (output == nullptr) fail("InitUpscaler returned nothing after a release");
        }

        float jx = 0.0f;
        float jy = 0.0f;
        GetJitterOffset_fn(&jx, &jy, frame + 1, phase);

        // The jitter moves the picture by a fraction of a pixel. Which way round the game does it is
        // what --jitter-sign selects; the plugin is handed the negated offset either way, as REFramework does.
        for (uint32_t y = 0; y < render_h; ++y) {
            auto c = color.row(y);
            auto d = (float*)depth.row(y);
            auto m = (uint16_t*)motion.row(y);
            const float v = ((float)y + 0.5f - opt.jitter_sign * jy) / (float)render_h;

            for (uint32_t x = 0; x < render_w; ++x) {
                const float u = ((float)x + 0.5f - opt.jitter_sign * jx) / (float)render_w;
                const auto p = scene(u, v, frame);

                if (opt.float_color) {
                    // A bright, unbounded colour buffer, as a game gives with HDR on.
                    auto c16 = (uint16_t*)c;
                    c16[x * 4 + 0] = to_half(p.r * 4.0f);
                    c16[x * 4 + 1] = to_half(p.g * 4.0f);
                    c16[x * 4 + 2] = to_half(p.b * 4.0f);
                    c16[x * 4 + 3] = to_half(1.0f);
                } else {
                    c[x * 4 + (opt.game_formats ? 2 : 0)] = to_byte(p.r);
                    c[x * 4 + 1] = to_byte(p.g);
                    c[x * 4 + (opt.game_formats ? 0 : 2)] = to_byte(p.b);
                    c[x * 4 + 3] = 255;
                }

                d[x] = p.depth;
                // Stored so that value * motion scale = movement in render pixels (y down).
                const float mx = p.mv_u * 2.0f * opt.motion_sign;
                const float my = p.mv_v * -2.0f * opt.motion_sign;

                if (opt.game_formats) {
                    auto m16 = (int16_t*)m;
                    m16[x * 4 + 0] = (int16_t)std::lround(std::clamp(mx, -1.0f, 1.0f) * 32767.0f);
                    m16[x * 4 + 1] = (int16_t)std::lround(std::clamp(my, -1.0f, 1.0f) * 32767.0f);
                    m16[x * 4 + 2] = 0;
                    m16[x * 4 + 3] = 0;
                } else {
                    m[x * 2 + 0] = to_half(mx);
                    m[x * 2 + 1] = to_half(my);
                }
            }
        }

        gpu.begin();
        color.copy(gpu);
        depth.copy(gpu);
        motion.copy(gpu);
        gpu.run();

        UpscaleParams params{};
        params.id = id;
        params.execute = true;
        params.reset = opt.reset_every > 0 && frame > 0 && frame % opt.reset_every == 0;
        params.color = color.texture.Get();
        params.motionVector = motion.texture.Get();
        params.depth = depth.texture.Get();
        params.mask = nullptr;
        params.destination = nullptr;
        params.motionScaleX = motion_scale_x;
        params.motionScaleY = motion_scale_y;
        params.renderSizeX = opt.impossible_size ? (float)k_display_w * 2.0f : (float)render_w;
        params.renderSizeY = opt.impossible_size ? (float)k_display_h * 2.0f : (float)render_h;
        params.jitterOffsetX = -jx;
        params.jitterOffsetY = -jy;
        params.sharpness = 0.0f;
        params.nearPlane = 0.1f;
        params.farPlane = 1000.0f;
        params.verticalFOV = 1.0f;
        EvaluateUpscaler_fn(&params);

        gpu.wait();
    }

    // Read the last output back.
    D3D12_RESOURCE_DESC out_desc = output->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t bytes = 0;
    gpu.device->GetCopyableFootprints(&out_desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    ComPtr<ID3D12Resource> readback{};
    if (FAILED(gpu.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) fail("readback buffer");

    gpu.begin();
    gpu.transition(output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = output;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;

    gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    gpu.transition(output, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    gpu.run();
    gpu.wait();

    std::vector<uint8_t> result(k_display_w * k_display_h * 4);
    uint8_t* mapped = nullptr;
    readback->Map(0, nullptr, (void**)&mapped);
    for (uint32_t y = 0; y < k_display_h; ++y) {
        std::memcpy(&result[(size_t)y * k_display_w * 4], mapped + footprint.Offset + (uint64_t)y * footprint.Footprint.RowPitch, k_display_w * 4);
    }
    readback->Unmap(0, nullptr);

    // What a clean render of the last frame at output size looks like (16 samples per pixel).
    std::vector<uint8_t> truth(result.size());
    for (uint32_t y = 0; y < k_display_h; ++y) {
        for (uint32_t x = 0; x < k_display_w; ++x) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            for (int sy = 0; sy < 4; ++sy) {
                for (int sx = 0; sx < 4; ++sx) {
                    const auto p = scene(((float)x + ((float)sx + 0.5f) / 4.0f) / (float)k_display_w, ((float)y + ((float)sy + 0.5f) / 4.0f) / (float)k_display_h, opt.frames - 1);
                    r += p.r; g += p.g; b += p.b;
                }
            }
            const size_t i = ((size_t)y * k_display_w + x) * 4;
            truth[i + 0] = to_byte(r / 16.0f);
            truth[i + 1] = to_byte(g / 16.0f);
            truth[i + 2] = to_byte(b / 16.0f);
            truth[i + 3] = 255;
        }
    }

    uint64_t sum = 0;
    for (size_t i = 0; i < result.size(); ++i) if ((i & 3) != 3) sum += result[i];
    std::printf("Average output brightness %.1f of 255\n", (double)sum / ((double)result.size() * 0.75));
    std::printf("Closeness to a clean render: %.2f dB\n", psnr(result, truth));

    // The same measure over the moving disc only, which is where wrong motion vectors show.
    std::vector<uint8_t> disc_result{};
    std::vector<uint8_t> disc_truth{};
    for (uint32_t y = 0; y < k_display_h; ++y) {
        for (uint32_t x = 0; x < k_display_w; ++x) {
            if (scene(((float)x + 0.5f) / (float)k_display_w, ((float)y + 0.5f) / (float)k_display_h, opt.frames - 1).depth > 0.5f) {
                const size_t i = ((size_t)y * k_display_w + x) * 4;
                disc_result.insert(disc_result.end(), result.begin() + i, result.begin() + i + 4);
                disc_truth.insert(disc_truth.end(), truth.begin() + i, truth.begin() + i + 4);
            }
        }
    }
    std::printf("Closeness on the moving part: %.2f dB\n", psnr(disc_result, disc_truth));

    FILE* file = nullptr;
    if (fopen_s(&file, opt.out.c_str(), "wb") != 0 || file == nullptr) fail("could not write the output file");
    std::fwrite(result.data(), 1, result.size(), file);
    std::fclose(file);

    // Optional export: 0 = the last frame was upscaled, 1 = it could not be.
    if (const auto status = (decltype(&GetUpscalerStatus))GetProcAddress(module, "GetUpscalerStatus"); status != nullptr) {
        std::printf("Status after the last frame: %d\n", status(id));
    }

    gpu.wait();

    // A game never tells the plugin it is closing. With --no-release the test ends the same way.
    if (!opt.no_release) {
        ReleaseUpscaleFeature_fn(id);
    }

    std::printf("OK\n");
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    const auto narrow = [](const wchar_t* text) {
        std::string out{};
        for (; *text != 0; ++text) out.push_back((char)*text);
        return out;
    };

    if (argc >= 4 && std::wstring{argv[1]} == L"compare") {
        const auto a = read_raw(narrow(argv[2]).c_str());
        const auto b = read_raw(narrow(argv[3]).c_str());
        int worst = 0;
        const auto value = psnr(a, b, &worst);
        std::printf("Closeness of the two results: %.2f dB, largest single difference %d of 255\n", value, worst);
        return 0;
    }

    if (argc < 4 || std::wstring{argv[1]} != L"run") {
        std::printf("usage: harness run <plugin.dll> <out.raw> [--method N] [--quality N] [--native] [--frames N] [--jitter-sign 1|-1] [--preset N]\n"
                    "       harness compare <a.raw> <b.raw>\n");
        return 2;
    }

    Options opt{};
    opt.plugin = argv[2];
    opt.out = narrow(argv[3]);

    for (int i = 4; i < argc; ++i) {
        const std::wstring arg{argv[i]};
        const auto next = [&]() { return i + 1 < argc ? _wtof(argv[++i]) : 0.0; };

        if (arg == L"--method") opt.method = (int)next();
        else if (arg == L"--quality") opt.quality = (int)next();
        else if (arg == L"--native") opt.native = true;
        else if (arg == L"--frames") opt.frames = (int)next();
        else if (arg == L"--jitter-sign") opt.jitter_sign = (float)next();
        else if (arg == L"--motion-sign") opt.motion_sign = (float)next();
        else if (arg == L"--recreate-every") opt.recreate_every = (int)next();
        else if (arg == L"--float-color") opt.float_color = true;
        else if (arg == L"--game-formats") opt.game_formats = true;
        else if (arg == L"--reset-every") opt.reset_every = (int)next();
        else if (arg == L"--sharpening") opt.sharpening = true;
        else if (arg == L"--no-release") opt.no_release = true;
        else if (arg == L"--impossible-size") opt.impossible_size = true;
        else if (arg == L"--preset") opt.preset = (int)next();
    }

    return run(opt);
}
