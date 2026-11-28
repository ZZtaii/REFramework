// XeSS through Intel's kit. The upscaler itself lives in Intel's signed libxess.dll.

#include <xess/xess.h>
#include <xess/xess_d3d12.h>

#include "plugin.hpp"

namespace upscaler {
namespace {

void xess_log(const char* message, xess_logging_level_t level) {
    if (level >= XESS_LOGGING_LEVEL_WARNING) {
        log("[XeSS] %s", message);
    }
}

xess_quality_settings_t xess_quality(Quality quality) {
    switch (quality) {
    case Quality::Performance: return XESS_QUALITY_SETTING_PERFORMANCE;
    case Quality::Quality: return XESS_QUALITY_SETTING_QUALITY;
    case Quality::UltraPerformance: return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    default: return XESS_QUALITY_SETTING_BALANCED;
    }
}

class Xess final : public Upscaler {
public:
    Xess(ID3D12Device* device, const FeatureDesc& desc) {
        auto result = xessD3D12CreateContext(device, &m_context);

        if (result != XESS_RESULT_SUCCESS) {
            log("XeSS: could not start (code %d)", (int)result);
            m_context = nullptr;
            return;
        }

        xessSetLoggingCallback(m_context, XESS_LOGGING_LEVEL_WARNING, xess_log);

        xess_d3d12_init_params_t init{};
        init.outputResolution = {desc.display_w, desc.display_h};
        init.qualitySetting = xess_quality(desc.quality);
        // Auto exposure is always on, whatever the host asks: the host supplies no exposure value, and
        // the original plugin does the same (verified by matching its output pixel for pixel).
        init.initFlags = XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE | (desc.depth_inverted ? XESS_INIT_FLAG_INVERTED_DEPTH : 0) |
                         (desc.mv_jittered ? XESS_INIT_FLAG_JITTERED_MV : 0);

        result = xessD3D12Init(m_context, &init);

        if (result != XESS_RESULT_SUCCESS) {
            log("XeSS: could not be set up for %ux%u (code %d)", desc.display_w, desc.display_h, (int)result);
            xessDestroyContext(m_context);
            m_context = nullptr;
            return;
        }

        xess_version_t version{};

        if (xessGetVersion(&version) == XESS_RESULT_SUCCESS) {
            log("XeSS: running version %u.%u.%u", (unsigned)version.major, (unsigned)version.minor, (unsigned)version.patch);
        }
    }

    ~Xess() override {
        if (m_context != nullptr) {
            xessDestroyContext(m_context);
        }
    }

    bool valid() const {
        return m_context != nullptr;
    }

    bool evaluate(ID3D12GraphicsCommandList* list, const Frame& frame) override {
        if (frame.mv_scale_x != m_mv_scale_x || frame.mv_scale_y != m_mv_scale_y) {
            xessSetVelocityScale(m_context, frame.mv_scale_x, frame.mv_scale_y);
            m_mv_scale_x = frame.mv_scale_x;
            m_mv_scale_y = frame.mv_scale_y;
        }

        xess_d3d12_execute_params_t params{};
        params.pColorTexture = frame.color;
        params.pVelocityTexture = frame.motion;
        params.pDepthTexture = frame.depth;
        params.pOutputTexture = frame.output;
        params.jitterOffsetX = frame.jitter_x;
        params.jitterOffsetY = frame.jitter_y;
        params.exposureScale = 1.0f;
        params.resetHistory = frame.reset ? 1 : 0;
        params.inputWidth = frame.render_w;
        params.inputHeight = frame.render_h;

        const auto result = xessD3D12Execute(m_context, list, &params);

        if (result != XESS_RESULT_SUCCESS) {
            if (m_failures++ < 5) {
                log("XeSS: the upscale step failed (code %d) at render size %ux%u", (int)result, frame.render_w, frame.render_h);
            }

            return false;
        }

        return true;
    }

private:
    xess_context_handle_t m_context{nullptr};
    float m_mv_scale_x{1.0f};
    float m_mv_scale_y{1.0f};
    uint32_t m_failures{0};
};

// libxess.dll is delay-loaded, so this plugin still loads when the file is not there.
bool xess_available() {
    return load_beside_plugin(L"libxess.dll");
}

std::unique_ptr<Upscaler> xess_create(ID3D12Device* device, const FeatureDesc& desc) {
    if (!xess_available()) {
        return nullptr;
    }

    auto xess = std::make_unique<Xess>(device, desc);
    return xess->valid() ? std::move(xess) : nullptr;
}

} // namespace

const Backend xess_backend{"XeSS", xess_available, xess_create};

} // namespace upscaler
