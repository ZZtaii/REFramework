#pragma once

// The C interface REFramework's TemporalUpscaler expects from PDPerfPlugin.dll.
// Layouts and names must stay exactly as they are: the host is built against them.

struct Coordinates {
    unsigned int X;
    unsigned int Y;
};

struct InitParams {
    int id;
    int upscaleMethod; // 0 DLSS, 1 FSR, 2 XeSS
    int qualityLevel;  // 0 Performance, 1 Balanced, 2 Quality, 3 Ultra Performance
    int displaySizeX;
    int displaySizeY;
    int format; // DXGI_FORMAT of the output
    bool isContentHDR;
    bool depthInverted;
    bool YAxisInverted;
    bool motionVetorsJittered;
    bool enableSharpening;
    bool enableAutoExposure;
};

struct UpscaleParams {
    int id;
    void* color;
    void* motionVector;
    void* depth;
    void* mask;
    void* resolvedColor = nullptr;
    void* destination;
    float renderSizeX;
    float renderSizeY;
    float sharpness;
    float jitterOffsetX;
    float jitterOffsetY;
    float motionScaleX;
    float motionScaleY;
    bool reset;
    float nearPlane;
    float farPlane;
    float verticalFOV;
    bool execute; // false = more calls follow this frame, submit on the last one
    void* cmdList = nullptr;
    Coordinates colorBase = {0, 0};
    Coordinates depthBase = {0, 0};
    Coordinates motionBase = {0, 0};
};

#ifndef PLUGIN_API
#define PLUGIN_API extern "C" __declspec(dllexport)
#endif

PLUGIN_API bool __stdcall SetupDirectX(void* item, int graphicsAPI);
PLUGIN_API void* __stdcall InitUpscaler(InitParams* params);
PLUGIN_API void* __stdcall SimpleInit(int id, int upscaleMethod, int qualityLevel, int displaySizeX, int displaySizeY, bool isContentHDR, bool depthInverted,
    bool YAxisInverted, bool motionVetorsJittered, bool enableSharpening, bool enableAutoExposure, int format);
PLUGIN_API void __stdcall EvaluateUpscaler(UpscaleParams* params);
PLUGIN_API void __stdcall SimpleEvaluate(int id, void* color, void* motionVector, void* depth, void* mask, void* destination, int renderSizeX, int renderSizeY,
    float sharpness, float jitterOffsetX, float jitterOffsetY, int motionScaleX, int motionScaleY, bool reset, float nearPlane, float farPlane,
    float verticalFOV, bool execute);
PLUGIN_API void __stdcall ReleaseUpscaleFeature(int id);
PLUGIN_API void __stdcall SetMotionScaleX(int id, float motionScaleX);
PLUGIN_API void __stdcall SetMotionScaleY(int id, float motionScaleY);
PLUGIN_API int __stdcall GetRenderWidth(int id);
PLUGIN_API int __stdcall GetRenderHeight(int id);
PLUGIN_API float __stdcall GetOptimalSharpness(int id);
PLUGIN_API float __stdcall GetOptimalMipmapBias(int id);
PLUGIN_API int __stdcall GetJitterPhaseCount(int id);
PLUGIN_API int __stdcall GetJitterOffset(float* outX, float* outY, int index, int phaseCount);
PLUGIN_API void __stdcall SetDebug(bool debug);
PLUGIN_API void __stdcall InitLogDelegate(void (*Log)(char* message, int iSize));
PLUGIN_API bool __stdcall IsUpscaleMethodAvailable(int upscaleMethod);
PLUGIN_API char* __stdcall GetUpscaleMethodName(int upscaleMethod);

// The two below are not in the original header. A host looks them up at runtime and copes without them.

// quality: 0 Performance, 1 Balanced, 2 Quality, 3 Ultra Performance, 5 DLAA.
// preset: the NGX render preset number (0 = let DLSS decide).
PLUGIN_API void __stdcall SetDLSSPreset(int quality, int preset);

// 0: the last frame was upscaled. 1: it could not be (the output texture still holds an older picture).
// -1: no such feature.
PLUGIN_API int __stdcall GetUpscalerStatus(int id);
