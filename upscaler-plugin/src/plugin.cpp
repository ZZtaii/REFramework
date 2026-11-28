// A PDPerfPlugin.dll-compatible upscaler backend for REFramework's TemporalUpscaler, built on the
// current NVIDIA, AMD and Intel kits. Direct3D 12 only.
//
// It deliberately does very little: it takes the textures and the command queue the host hands over,
// records the upscale on its own command list and writes its own output texture. It hooks nothing and
// never touches game memory.

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <unordered_map>

#include <windows.h>
#include <wrl/client.h>

#include "interface.h"
#include "plugin.hpp"

using Microsoft::WRL::ComPtr;
using namespace upscaler;

namespace {

void (*g_log_delegate)(char* message, int size) = nullptr;
HMODULE g_module = nullptr;

// Our own command lists. A small ring, so a list is only reused once the GPU is done with it.
struct CommandSlot {
    ComPtr<ID3D12CommandAllocator> allocator{};
    ComPtr<ID3D12GraphicsCommandList> list{};
    uint64_t fence_value{0};
};

struct Feature {
    FeatureDesc desc{};
    ComPtr<ID3D12Resource> output{};
    std::unique_ptr<Upscaler> upscaler{};
    float mv_scale_x{1.0f};
    float mv_scale_y{1.0f};
    std::chrono::steady_clock::time_point last_frame{};
    bool logged_inputs{false};
    bool failing{false}; // the last frame could not be upscaled
};

// Everything the plugin holds. It is never destroyed on purpose: the host never says when the game is
// closing, and destructors that ran while the process comes down would call into the vendors' DLLs and
// Direct3D after those have already been shut down.
struct State {
    std::recursive_mutex mutex{}; // the host calls in from its present thread and its UI thread
    ComPtr<ID3D12Device> device{};
    ComPtr<ID3D12CommandQueue> queue{};
    std::array<CommandSlot, 4> slots{};
    size_t next_slot{0};
    CommandSlot* open_slot{nullptr};
    ComPtr<ID3D12Fence> fence{};
    uint64_t fence_counter{0};
    HANDLE fence_event{nullptr};
    std::unordered_map<int, Feature> features{};
};

State& g = *new State{};

const Backend* backend_for(int method) {
    switch ((Method)method) {
    case Method::DLSS: return &dlss_backend;
    case Method::FSR: return &fsr_backend;
    case Method::XeSS: return &xess_backend;
    default: return nullptr;
    }
}

// Returns only once the GPU has really finished that work: what waits on this is about to reuse or destroy
// something the GPU may still be using. The completed value is checked again after every wake-up, so a
// stale signal cannot end the wait early. A removed device reports every value as completed.
void wait_for_fence(uint64_t value) {
    if (g.fence == nullptr) {
        return;
    }

    while (g.fence->GetCompletedValue() < value) {
        if (FAILED(g.fence->SetEventOnCompletion(value, g.fence_event))) {
            return;
        }

        WaitForSingleObject(g.fence_event, 100);
    }
}

// Problems with our own command lists would otherwise repeat on every frame.
void log_command_failure(const char* what) {
    static uint32_t logged = 0;

    if (logged++ < 5) {
        log("%s", what);
    }
}

ID3D12GraphicsCommandList* begin_commands() {
    if (g.open_slot != nullptr) {
        return g.open_slot->list.Get();
    }

    auto& slot = g.slots[g.next_slot];
    g.next_slot = (g.next_slot + 1) % g.slots.size();
    wait_for_fence(slot.fence_value);

    if (FAILED(slot.allocator->Reset()) || FAILED(slot.list->Reset(slot.allocator.Get(), nullptr))) {
        log_command_failure("Could not reset the command list");
        return nullptr;
    }

    g.open_slot = &slot;
    return slot.list.Get();
}

void submit_commands() {
    if (g.open_slot == nullptr) {
        return;
    }

    auto& slot = *g.open_slot;
    g.open_slot = nullptr;

    if (FAILED(slot.list->Close())) {
        log_command_failure("Could not close the command list");
        return;
    }

    ID3D12CommandList* lists[] = {slot.list.Get()};
    g.queue->ExecuteCommandLists(1, lists);
    slot.fence_value = ++g.fence_counter;
    g.queue->Signal(g.fence.Get(), slot.fence_value);
}

// A back buffer may be sRGB, which cannot be written as an unordered access texture.
// The plain format of the same family copies onto it unchanged.
DXGI_FORMAT writable_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return format;
    }
}

// Display size / render size. One table for every method, as in the original plugin, so switching
// method never changes the resolution the game renders at.
float render_scale(Quality quality) {
    switch (quality) {
    case Quality::Performance: return 2.0f;
    case Quality::Quality: return 1.5f;
    case Quality::UltraPerformance: return 3.0f;
    default: return 1.0f / 0.58f; // Balanced
    }
}

float halton(int index, int base) {
    float fraction = 1.0f;
    float result = 0.0f;

    while (index > 0) {
        fraction /= (float)base;
        result += fraction * (float)(index % base);
        index /= base;
    }

    return result;
}

Feature* find_feature(int id) {
    const auto it = g.features.find(id);
    return it != g.features.end() ? &it->second : nullptr;
}

} // namespace

namespace upscaler {

void log(const char* format, ...) {
    char buffer[1024]{};
    va_list args;
    va_start(args, format);
    const auto length = vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);

    if (g_log_delegate != nullptr) {
        g_log_delegate(buffer, length < 0 ? 0 : (length < (int)sizeof(buffer) ? length : (int)sizeof(buffer) - 1));
    } else {
        OutputDebugStringA(buffer);
        OutputDebugStringA("\n");
    }
}

const std::wstring& plugin_dir() {
    static const std::wstring dir = []() {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(g_module, path, MAX_PATH);
        std::wstring result{path};
        const auto slash = result.find_last_of(L"\\/");
        return slash != std::wstring::npos ? result.substr(0, slash + 1) : std::wstring{};
    }();

    return dir;
}

void wait_for_gpu() {
    wait_for_fence(g.fence_counter);
}

bool load_beside_plugin(const wchar_t* dll_name) {
    return LoadLibraryW((plugin_dir() + dll_name).c_str()) != nullptr;
}

} // namespace upscaler

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);

        // The vendors' code keeps pointers to callbacks in this DLL, so it must never be unloaded early.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)&DllMain, &pinned);
    } else if (reason == DLL_PROCESS_DETACH) {
        // The process is going away. Nothing is cleaned up (see State); just stop talking to the host.
        g_log_delegate = nullptr;
    }

    return TRUE;
}

bool __stdcall SetupDirectX(void* item, int graphicsAPI) {
    std::scoped_lock _{g.mutex};

    constexpr int api_d3d12 = 1;

    if (graphicsAPI != api_d3d12 || item == nullptr) {
        log("Only Direct3D 12 is supported by this upscaler plugin");
        return false;
    }

    g.queue = (ID3D12CommandQueue*)item;

    if (FAILED(g.queue->GetDevice(IID_PPV_ARGS(&g.device)))) {
        log("Could not get the Direct3D 12 device from the command queue");
        g.queue.Reset();
        return false;
    }

    const auto type = g.queue->GetDesc().Type;

    for (auto& slot : g.slots) {
        if (FAILED(g.device->CreateCommandAllocator(type, IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(g.device->CreateCommandList(0, type, slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.list)))) {
            log("Could not create the command lists");
            g.queue.Reset();
            g.device.Reset();
            return false;
        }

        slot.list->Close();
        slot.fence_value = 0;
    }

    if (FAILED(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)))) {
        log("Could not create the fence");
        g.queue.Reset();
        g.device.Reset();
        return false;
    }

    g.fence_counter = 0;
    g.open_slot = nullptr;

    if (g.fence_event == nullptr) {
        g.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    return true;
}

void* __stdcall InitUpscaler(InitParams* params) {
    std::scoped_lock _{g.mutex};

    if (params == nullptr || g.device == nullptr) {
        return nullptr;
    }

    const auto backend = backend_for(params->upscaleMethod);

    if (backend == nullptr || params->displaySizeX <= 0 || params->displaySizeY <= 0) {
        return nullptr;
    }

    ReleaseUpscaleFeature(params->id);

    Feature feature{};
    feature.desc.method = (Method)params->upscaleMethod;
    feature.desc.quality = (Quality)std::clamp(params->qualityLevel, 0, 3);
    feature.desc.display_w = (uint32_t)params->displaySizeX;
    feature.desc.display_h = (uint32_t)params->displaySizeY;
    feature.desc.format = writable_format((DXGI_FORMAT)params->format);
    feature.desc.hdr = params->isContentHDR;
    feature.desc.depth_inverted = params->depthInverted;
    feature.desc.mv_jittered = params->motionVetorsJittered;
    feature.desc.sharpening = params->enableSharpening;
    feature.desc.auto_exposure = params->enableAutoExposure;

    const auto scale = render_scale(feature.desc.quality);
    feature.desc.render_w = (uint32_t)std::lround((float)feature.desc.display_w / scale);
    feature.desc.render_h = (uint32_t)std::lround((float)feature.desc.display_h / scale);

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = feature.desc.display_w;
    texture.Height = feature.desc.display_h;
    texture.DepthOrArraySize = 1;
    texture.MipLevels = 1;
    texture.Format = feature.desc.format;
    texture.SampleDesc.Count = 1;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    // The host copies from this texture expecting it in the unordered access state, so it stays there.
    if (FAILED(g.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            IID_PPV_ARGS(&feature.output)))) {
        log("Could not create the %ux%u output texture (format %d)", feature.desc.display_w, feature.desc.display_h, (int)feature.desc.format);
        return nullptr;
    }

    feature.output->SetName(L"Upscaler output");
    feature.upscaler = backend->create(g.device.Get(), feature.desc);

    if (feature.upscaler == nullptr) {
        log("%s could not be started", backend->name);
        return nullptr;
    }

    log("%s feature %d: output %ux%u, render %ux%u", backend->name, params->id, feature.desc.display_w, feature.desc.display_h,
        feature.desc.render_w, feature.desc.render_h);

    const auto output = feature.output.Get();
    g.features[params->id] = std::move(feature);
    return output;
}

void* __stdcall SimpleInit(int id, int upscaleMethod, int qualityLevel, int displaySizeX, int displaySizeY, bool isContentHDR, bool depthInverted,
    bool YAxisInverted, bool motionVetorsJittered, bool enableSharpening, bool enableAutoExposure, int format) {
    InitParams params{id, upscaleMethod, qualityLevel, displaySizeX, displaySizeY, format, isContentHDR, depthInverted, YAxisInverted,
        motionVetorsJittered, enableSharpening, enableAutoExposure};
    return InitUpscaler(&params);
}

void __stdcall EvaluateUpscaler(UpscaleParams* params) {
    std::scoped_lock _{g.mutex};

    if (params == nullptr || g.queue == nullptr) {
        return;
    }

    const auto feature = find_feature(params->id);

    if (feature != nullptr && params->color != nullptr && params->depth != nullptr && params->motionVector != nullptr) {
        const auto now = std::chrono::steady_clock::now();
        auto frame_ms = std::chrono::duration<float, std::milli>(now - feature->last_frame).count();
        feature->last_frame = now;

        // The first frame, or one after a pause, has no meaningful frame time.
        if (frame_ms <= 0.0f || frame_ms > 250.0f) {
            frame_ms = 1000.0f / 60.0f;
        }

        Frame frame{};
        frame.color = (ID3D12Resource*)params->color;
        frame.depth = (ID3D12Resource*)params->depth;
        frame.motion = (ID3D12Resource*)params->motionVector;
        frame.output = params->destination != nullptr ? (ID3D12Resource*)params->destination : feature->output.Get();
        frame.render_w = (uint32_t)params->renderSizeX;
        frame.render_h = (uint32_t)params->renderSizeY;
        frame.jitter_x = params->jitterOffsetX;
        frame.jitter_y = params->jitterOffsetY;
        frame.mv_scale_x = params->motionScaleX != 0.0f ? params->motionScaleX : feature->mv_scale_x;
        frame.mv_scale_y = params->motionScaleY != 0.0f ? params->motionScaleY : feature->mv_scale_y;
        frame.sharpness = params->sharpness;
        frame.near_plane = params->nearPlane;
        frame.far_plane = params->farPlane;
        frame.fov_y = params->verticalFOV;
        frame.frame_ms = frame_ms;
        frame.reset = params->reset;

        // Once per feature: what the game actually hands over. The first thing to look at when a picture is off.
        if (!feature->logged_inputs) {
            feature->logged_inputs = true;
            const auto color = frame.color->GetDesc();
            const auto depth = frame.depth->GetDesc();
            const auto motion = frame.motion->GetDesc();
            log("Inputs: colour %ux%u format %d, depth %ux%u format %d, motion vectors %ux%u format %d, render size %ux%u", (unsigned)color.Width,
                color.Height, (int)color.Format, (unsigned)depth.Width, depth.Height, (int)depth.Format, (unsigned)motion.Width, motion.Height,
                (int)motion.Format, frame.render_w, frame.render_h);
        }

        // Remembered for GetUpscalerStatus: a frame that could not be upscaled leaves the output texture
        // as it was, and the host needs to know that to avoid showing a frozen picture.
        feature->failing = true;

        if (frame.render_w > 0 && frame.render_h > 0) {
            if (const auto list = begin_commands(); list != nullptr) {
                feature->failing = !feature->upscaler->evaluate(list, frame);
            }
        }
    }

    if (params->execute) {
        submit_commands();
    }
}

void __stdcall SimpleEvaluate(int id, void* color, void* motionVector, void* depth, void* mask, void* destination, int renderSizeX, int renderSizeY,
    float sharpness, float jitterOffsetX, float jitterOffsetY, int motionScaleX, int motionScaleY, bool reset, float nearPlane, float farPlane,
    float verticalFOV, bool execute) {
    UpscaleParams params{};
    params.id = id;
    params.color = color;
    params.motionVector = motionVector;
    params.depth = depth;
    params.mask = mask;
    params.destination = destination;
    params.renderSizeX = (float)renderSizeX;
    params.renderSizeY = (float)renderSizeY;
    params.sharpness = sharpness;
    params.jitterOffsetX = jitterOffsetX;
    params.jitterOffsetY = jitterOffsetY;
    params.motionScaleX = (float)motionScaleX;
    params.motionScaleY = (float)motionScaleY;
    params.reset = reset;
    params.nearPlane = nearPlane;
    params.farPlane = farPlane;
    params.verticalFOV = verticalFOV;
    params.execute = execute;
    EvaluateUpscaler(&params);
}

void __stdcall ReleaseUpscaleFeature(int id) {
    std::scoped_lock _{g.mutex};

    if (find_feature(id) == nullptr) {
        return;
    }

    // Nothing of ours may still be running on the GPU when the feature and its texture go away.
    submit_commands();
    wait_for_fence(g.fence_counter);
    g.features.erase(id);
}

void __stdcall SetMotionScaleX(int id, float motionScaleX) {
    std::scoped_lock _{g.mutex};

    if (const auto feature = find_feature(id); feature != nullptr) {
        feature->mv_scale_x = motionScaleX;
    }
}

void __stdcall SetMotionScaleY(int id, float motionScaleY) {
    std::scoped_lock _{g.mutex};

    if (const auto feature = find_feature(id); feature != nullptr) {
        feature->mv_scale_y = motionScaleY;
    }
}

int __stdcall GetRenderWidth(int id) {
    std::scoped_lock _{g.mutex};
    const auto feature = find_feature(id);
    return feature != nullptr ? (int)feature->desc.render_w : 0;
}

int __stdcall GetRenderHeight(int id) {
    std::scoped_lock _{g.mutex};
    const auto feature = find_feature(id);
    return feature != nullptr ? (int)feature->desc.render_h : 0;
}

float __stdcall GetOptimalSharpness(int) {
    return 0.0f;
}

// Texture detail to ask of the game so a lower render size does not look soft (the usual upscaler formula).
float __stdcall GetOptimalMipmapBias(int id) {
    std::scoped_lock _{g.mutex};
    const auto feature = find_feature(id);

    if (feature == nullptr || feature->desc.render_w == 0) {
        return 0.0f;
    }

    return std::log2((float)feature->desc.render_w / (float)feature->desc.display_w) - 1.0f;
}

// Jitter follows the usual Halton(2,3) scheme: more positions the further the image is upscaled.
int __stdcall GetJitterPhaseCount(int id) {
    std::scoped_lock _{g.mutex};
    const auto feature = find_feature(id);

    if (feature == nullptr || feature->desc.render_w == 0) {
        return 8;
    }

    const auto ratio = (float)feature->desc.display_w / (float)feature->desc.render_w;
    return (int)(8.0f * ratio * ratio);
}

// Offsets in render pixels, each in -0.5 to 0.5. Returns 0 for success, like the kit this mirrors.
int __stdcall GetJitterOffset(float* outX, float* outY, int index, int phaseCount) {
    if (outX == nullptr || outY == nullptr) {
        return 1;
    }

    if (phaseCount < 1) {
        phaseCount = 1;
    }

    const auto step = (((index % phaseCount) + phaseCount) % phaseCount) + 1;
    *outX = halton(step, 2) - 0.5f;
    *outY = halton(step, 3) - 0.5f;
    return 0;
}

void __stdcall SetDebug(bool) {
}

void __stdcall InitLogDelegate(void (*Log)(char* message, int iSize)) {
    g_log_delegate = Log;
}

bool __stdcall IsUpscaleMethodAvailable(int upscaleMethod) {
    const auto backend = backend_for(upscaleMethod);
    return backend != nullptr && backend->available();
}

char* __stdcall GetUpscaleMethodName(int upscaleMethod) {
    const auto backend = backend_for(upscaleMethod);
    return backend != nullptr ? (char*)backend->name : nullptr;
}

// 0: the last frame was upscaled. 1: it could not be, so the output texture still holds an older picture.
// -1: no such feature.
int __stdcall GetUpscalerStatus(int id) {
    std::scoped_lock _{g.mutex};
    const auto feature = find_feature(id);
    return feature == nullptr ? -1 : (feature->failing ? 1 : 0);
}

void __stdcall SetDLSSPreset(int quality, int preset) {
    std::scoped_lock _{g.mutex};
    upscaler::set_dlss_preset(quality, preset);
}
