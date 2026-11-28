// DLSS through NVIDIA's NGX kit. The model itself lives in nvngx_dlss.dll, which the user supplies
// and can swap for a newer one.

#include <array>
#include <filesystem>

#include <dxgi.h>
#include <wrl/client.h>

#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>

#include "plugin.hpp"

namespace upscaler {
namespace {

// NGX wants an id for the "application". A fixed one of our own, not any game's.
constexpr const char* k_project_id = "6d2f8c1e-4b7a-4f0e-9c35-a1d84e7b20f6";

ID3D12Device* g_ngx_device = nullptr;
NVSDK_NGX_Parameter* g_parameters = nullptr;

// Render preset per quality mode, as set through SetDLSSPreset. Index 4 is unused, 5 is DLAA.
std::array<int, 6> g_presets{};

std::wstring dlss_dll_dir() {
    for (const auto* sub : {L"", L"DLSS\\"}) {
        const auto dir = plugin_dir() + sub;
        std::error_code ec{};

        if (std::filesystem::exists(dir + L"nvngx_dlss.dll", ec)) {
            return dir;
        }
    }

    return {};
}

void NVSDK_CONV ngx_log(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
    log("[NGX] %s", message);
}

bool start_ngx(ID3D12Device* device) {
    if (g_ngx_device == device && g_parameters != nullptr) {
        return true;
    }

    const auto dll_dir = dlss_dll_dir();
    const wchar_t* paths[] = {dll_dir.c_str()};

    NVSDK_NGX_FeatureCommonInfo info{};
    info.PathListInfo.Path = paths;
    info.PathListInfo.Length = 1;
    // Everything NGX has to say goes through the host's log. It writes no files of its own.
    info.LoggingInfo.LoggingCallback = ngx_log;
    info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    info.LoggingInfo.DisableOtherLoggingSinks = true;

    auto result = NVSDK_NGX_D3D12_Init_with_ProjectID(k_project_id, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", plugin_dir().c_str(), device, &info);

    if (NVSDK_NGX_FAILED(result)) {
        log("DLSS: NGX could not start (0x%08x). It needs an NVIDIA RTX card and a current driver.", (unsigned)result);
        return false;
    }

    result = NVSDK_NGX_D3D12_GetCapabilityParameters(&g_parameters);

    if (NVSDK_NGX_FAILED(result) || g_parameters == nullptr) {
        log("DLSS: could not read what NGX supports (0x%08x)", (unsigned)result);
        NVSDK_NGX_D3D12_Shutdown1(device);
        return false;
    }

    int available = 0;
    g_parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available);

    if (available == 0) {
        log("DLSS: not available on this card or driver");
        NVSDK_NGX_D3D12_DestroyParameters(g_parameters);
        g_parameters = nullptr;
        NVSDK_NGX_D3D12_Shutdown1(device);
        return false;
    }

    g_ngx_device = device;
    return true;
}

NVSDK_NGX_PerfQuality_Value ngx_quality(Quality quality) {
    switch (quality) {
    case Quality::Performance: return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    case Quality::Quality: return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    case Quality::UltraPerformance: return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
    default: return NVSDK_NGX_PerfQuality_Value_Balanced;
    }
}

class Dlss final : public Upscaler {
public:
    explicit Dlss(const FeatureDesc& desc)
        : m_desc{desc} {
    }

    ~Dlss() override {
        if (m_handle != nullptr) {
            NVSDK_NGX_D3D12_ReleaseFeature(m_handle);
        }
    }

    bool evaluate(ID3D12GraphicsCommandList* list, const Frame& frame) override {
        // The feature is made for the size the game really renders at, which the host can change at any
        // time (native resolution on or off) without telling anyone. DLSS rejects sizes too far from the
        // one a feature was made for, and a rejected frame leaves a frozen picture on screen.
        const auto size_changed = frame.render_w != m_created_w || frame.render_h != m_created_h;

        if (m_handle != nullptr && size_changed) {
            wait_for_gpu();
            NVSDK_NGX_D3D12_ReleaseFeature(m_handle);
            m_handle = nullptr;
        }

        if (m_handle == nullptr) {
            // A creation that failed is tried again every couple of seconds, and at once for a new size.
            if (m_frames_until_retry > 0 && !size_changed) {
                --m_frames_until_retry;
                return false;
            }

            if (!create(list, frame.render_w, frame.render_h)) {
                m_frames_until_retry = 120;
                return false;
            }
        }

        NVSDK_NGX_D3D12_DLSS_Eval_Params params{};
        params.Feature.pInColor = frame.color;
        params.Feature.pInOutput = frame.output;
        params.pInDepth = frame.depth;
        params.pInMotionVectors = frame.motion;
        params.InJitterOffsetX = frame.jitter_x;
        params.InJitterOffsetY = frame.jitter_y;
        params.InRenderSubrectDimensions = {frame.render_w, frame.render_h};
        params.InReset = frame.reset ? 1 : 0;
        params.InMVScaleX = frame.mv_scale_x;
        params.InMVScaleY = frame.mv_scale_y;

        const auto result = NGX_D3D12_EVALUATE_DLSS_EXT(list, m_handle, g_parameters, &params);

        if (NVSDK_NGX_FAILED(result)) {
            if (m_failures++ < 5) {
                log("DLSS: the upscale step failed (0x%08x) at render size %ux%u", (unsigned)result, frame.render_w, frame.render_h);
            }

            return false;
        }

        return true;
    }

private:
    bool create(ID3D12GraphicsCommandList* list, uint32_t render_w, uint32_t render_h) {
        m_created_w = render_w;
        m_created_h = render_h;

        constexpr const char* preset_names[] = {
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
            nullptr,
            NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
        };

        for (size_t i = 0; i < g_presets.size(); ++i) {
            if (preset_names[i] != nullptr) {
                g_parameters->Set(preset_names[i], (unsigned int)g_presets[i]);
            }
        }

        NVSDK_NGX_DLSS_Create_Params params{};
        params.Feature.InWidth = render_w;
        params.Feature.InHeight = render_h;
        params.Feature.InTargetWidth = m_desc.display_w;
        params.Feature.InTargetHeight = m_desc.display_h;
        // Rendering at (one pixel short of) the output size is DLAA, whatever quality level is still selected.
        const auto native = render_w + 1 >= m_desc.display_w && render_h + 1 >= m_desc.display_h;
        params.Feature.InPerfQualityValue = native ? NVSDK_NGX_PerfQuality_Value_DLAA : ngx_quality(m_desc.quality);
        params.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | (m_desc.hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0) |
                                      (m_desc.depth_inverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0) |
                                      (m_desc.mv_jittered ? NVSDK_NGX_DLSS_Feature_Flags_MVJittered : 0) |
                                      (m_desc.auto_exposure ? NVSDK_NGX_DLSS_Feature_Flags_AutoExposure : 0);

        auto result = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &m_handle, g_parameters, &params);

        if (native && (NVSDK_NGX_FAILED(result) || m_handle == nullptr)) {
            // An nvngx_dlss.dll from before DLAA existed does not know that mode. The selected level works there.
            params.Feature.InPerfQualityValue = ngx_quality(m_desc.quality);
            result = NGX_D3D12_CREATE_DLSS_EXT(list, 1, 1, &m_handle, g_parameters, &params);
        }

        if (NVSDK_NGX_FAILED(result) || m_handle == nullptr) {
            if (m_failures++ < 5) {
                log("DLSS: the feature could not be created (0x%08x) for render size %ux%u", (unsigned)result, render_w, render_h);
            }

            m_handle = nullptr;
            return false;
        }

        log("DLSS: created for %ux%u -> %ux%u%s, preset %d", render_w, render_h, m_desc.display_w, m_desc.display_h, native ? " (DLAA)" : "",
            g_presets[native ? 5 : (size_t)m_desc.quality]);
        return true;
    }

    FeatureDesc m_desc{};
    NVSDK_NGX_Handle* m_handle{nullptr};
    uint32_t m_created_w{0};
    uint32_t m_created_h{0};
    uint32_t m_frames_until_retry{0};
    uint32_t m_failures{0};
};

// DLSS only runs on NVIDIA cards. Without this check it would be offered, and chosen first, on any PC
// that merely has the DLL, and the host cannot get past a first choice that fails to start.
bool has_nvidia_card() {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory{};

    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return true; // cannot tell: let NGX decide
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter{};

    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc{};

        if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE) {
            return true;
        }

        adapter.Reset();
    }

    return false;
}

bool dlss_available() {
    static const bool available = !dlss_dll_dir().empty() && has_nvidia_card();
    return available;
}

std::unique_ptr<Upscaler> dlss_create(ID3D12Device* device, const FeatureDesc& desc) {
    if (!start_ngx(device)) {
        return nullptr;
    }

    return std::make_unique<Dlss>(desc);
}

} // namespace

void set_dlss_preset(int quality, int preset) {
    if (quality >= 0 && quality < (int)g_presets.size()) {
        g_presets[(size_t)quality] = preset;
    }
}

const Backend dlss_backend{"DLSS", dlss_available, dlss_create};

} // namespace upscaler
