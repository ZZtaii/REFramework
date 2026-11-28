#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include <d3d12.h>

namespace upscaler {

// Numbers are part of the host interface (InitParams::upscaleMethod / qualityLevel).
enum class Method : int { DLSS = 0, FSR = 1, XeSS = 2 };
enum class Quality : int { Performance = 0, Balanced = 1, Quality = 2, UltraPerformance = 3 };

struct FeatureDesc {
    Method method{};
    Quality quality{};
    uint32_t display_w{};
    uint32_t display_h{};
    uint32_t render_w{}; // the quality level's usual render size; a frame may come in at another size
    uint32_t render_h{};
    DXGI_FORMAT format{};
    bool hdr{};
    bool depth_inverted{};
    bool mv_jittered{};
    bool sharpening{};
    bool auto_exposure{};
};

// One frame's inputs, as the host hands them over. The game's textures are used as they are:
// nothing here changes their state.
struct Frame {
    ID3D12Resource* color{};
    ID3D12Resource* depth{};
    ID3D12Resource* motion{};
    ID3D12Resource* output{};
    uint32_t render_w{};
    uint32_t render_h{};
    float jitter_x{};
    float jitter_y{};
    float mv_scale_x{};
    float mv_scale_y{};
    float sharpness{};
    float near_plane{};
    float far_plane{};
    float fov_y{};
    float frame_ms{};
    bool reset{};
};

class Upscaler {
public:
    virtual ~Upscaler() = default;

    // Records one upscale onto the command list. The vendor feature is created on the first call,
    // and again when the render size changes, because only then are all its inputs known.
    virtual bool evaluate(ID3D12GraphicsCommandList* list, const Frame& frame) = 0;
};

struct Backend {
    const char* name;
    bool (*available)(); // asked before a device exists: is the vendor's DLL there?
    std::unique_ptr<Upscaler> (*create)(ID3D12Device* device, const FeatureDesc& desc);
};

extern const Backend dlss_backend;
extern const Backend fsr_backend;
extern const Backend xess_backend;

void log(const char* format, ...);

// Folder this DLL is in, with a trailing backslash. The vendor DLLs are looked for there.
const std::wstring& plugin_dir();

// Waits until the GPU has finished everything this plugin submitted. Needed before a vendor feature
// that earlier frames used is destroyed.
void wait_for_gpu();

// True when the file exists next to this DLL and loads.
bool load_beside_plugin(const wchar_t* dll_name);

// quality: 0 Performance, 1 Balanced, 2 Quality, 3 Ultra Performance, 5 DLAA. preset 0 = DLSS decides.
void set_dlss_preset(int quality, int preset);

} // namespace upscaler
