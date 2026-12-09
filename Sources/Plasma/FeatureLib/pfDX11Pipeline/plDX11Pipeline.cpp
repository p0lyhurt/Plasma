/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools
Copyright (C) 2011 Cyan Worlds, Inc.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#include "plDX11Pipeline.h"

#include "hsColorRGBA.h"
#include "hsTimer.h"
#include "plAvatar/plArmatureMod.h"
#include "plAvatar/plAvatarClothing.h"
#include "plDrawable/plAccessGeometry.h"
#include "plDrawable/plAccessSpan.h"
#include "plDrawable/plParticleFiller.h"
#include "plDrawable/plWaveSetShaderConsts.h"
#include "plGImage/plCubicEnvironmap.h"
#include "plGImage/plDynamicTextMap.h"
#include "plGImage/plMipmap.h"
#include "plGImage/hsCodecManager.h"
#include "plGLight/plLightInfo.h"
#include "plPipeline/plFogEnvironment.h"
#include "plPipeline/plDynamicEnvMap.h"
#include "pnSceneObject/plDrawInterface.h"
#include "pnSceneObject/plSceneObject.h"
#include "plScene/plPageTreeMgr.h"
#include "plScene/plRenderRequest.h"
#include "plScene/plVisMgr.h"
#include "plSurface/hsGMaterial.h"
#include "plSurface/plLayerInterface.h"
#include "plSurface/plShader.h"
#include "plSurface/plShaderTable.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <string_theory/format>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

using Microsoft::WRL::ComPtr;

namespace
{
const hsG3DDeviceModeRecord kOffscreenMode(hsG3DDeviceRecord{}, hsG3DDeviceMode(1, 1, 32));

constexpr size_t kTextureStages = 4;
constexpr UINT kCursorSegments = 32;
constexpr UINT kTeleportArcSegments = 32;
constexpr UINT kSwimIconSteps = 16;
constexpr size_t kProjectionTextureSlot = 2 * kTextureStages;
constexpr size_t kTextureSlots = kProjectionTextureSlot + 1;
constexpr size_t kUVChannels = 8;
constexpr size_t kSceneLights = 8;

constexpr char kSceneShader[] =
#define GMAT_STATE_ENUM_START(name)
#define GMAT_STATE_ENUM_VALUE(name, value) "static const uint " #name " = " #value ";\n"
#define GMAT_STATE_ENUM_END(name)
#include "hsGMatStateEnums.h"
#undef GMAT_STATE_ENUM_START
#undef GMAT_STATE_ENUM_VALUE
#undef GMAT_STATE_ENUM_END
R"(
struct TextureStage
{
    row_major float4x4 uvTransform;
    uint4 state; // blend flags, UV source, texture present, cubemap
};

struct SceneLight
{
    float4 position;    // xyz and maximum range
    float4 direction;   // toward the light and spot outer cosine
    float4 attenuation; // constant, linear, quadratic, spot exponent
    float4 diffuse;     // RGB and type (0 directional, 1 point, 2 spot)
    float4 ambient;     // RGB and spot inner cosine
    float4 specular;
};

cbuffer DrawConstants : register(b0)
{
    row_major float4x4 localToClip;
    row_major float4x4 displayProjection;
    float4 materialColor;
    float4 preshade;
    float4 parameters; // stage count, vertex color weight, alpha cutoff, reserved
    float4 displayMode;
    TextureStage stages[4];
    row_major float4x4 localToWorld;
    row_major float4x4 normalToWorld;
    float4 cameraPosition; // xyz and light count
    float4 diffuseMaterial;
    float4 ambientMaterial;
    float4 specularMaterial; // RGB and shininess
    SceneLight lights[8];
    row_major float4x4 worldToCamera;
    float4 fogColor; // RGB and fog type (0 off, 1 linear, 2 exp, 3 exp2)
    float4 fogParameters; // start, end, density, reserved
    row_major float4x4 worldToProjector;
    float4 projectionParameters; // enabled, perspective, reserved, reserved
};

Texture2D textures[4] : register(t0);
TextureCube environmentMaps[4] : register(t4);
Texture2D projectorTexture : register(t8);
SamplerState samplers[4] : register(s0);
SamplerState projectorSampler : register(s4);

struct VertexInput
{
    float3 position : POSITION;
    float4 color : COLOR;
    float3 normal : NORMAL;
    float3 uv[8] : TEXCOORD0;
};

struct FragmentInput
{
    float4 position : SV_Position;
    float4 color : COLOR;
    float3 uv[4] : TEXCOORD0;
    float3 illumination : TEXCOORD4;
    float3 highlight : TEXCOORD5;
    float fogDepth : TEXCOORD6;
    float3 projectorUV : TEXCOORD7;
};

float3 UnitDirection(float3 value)
{
    return value * rsqrt(max(dot(value, value), 1e-10));
}

void CalculateLighting(float3 worldPosition, float3 normal, float3 vertexColor,
                       out float3 illumination, out float3 highlight)
{
    illumination = 0;
    highlight = 0;
    if (cameraPosition.w == 0)
        return;

    const float3 view = UnitDirection(cameraPosition.xyz - worldPosition);
    float3 diffuse = 0;
    float3 ambient = 0;
    [loop]
    for (uint i = 0; i < (uint)cameraPosition.w; ++i) {
        const SceneLight light = lights[i];
        float3 direction = light.direction.xyz;
        float strength = 1.0;
        if (light.diffuse.w > 0) {
            const float3 toLight = light.position.xyz - worldPosition;
            const float distance = length(toLight);
            if (distance > light.position.w)
                continue;
            direction = toLight / max(distance, 1e-5);
            strength = rcp(max(dot(light.attenuation.xyz, float3(1, distance, distance * distance)), 1e-5));
            if (light.diffuse.w > 1) {
                const float cosine = dot(direction, light.direction.xyz);
                if (cosine <= light.direction.w)
                    continue;
                const float cone = saturate((cosine - light.direction.w) /
                                            max(light.ambient.w - light.direction.w, 1e-5));
                strength *= pow(cone, light.attenuation.w);
            }
        }
        const float facing = max(dot(normal, direction), 0.0);
        diffuse += light.diffuse.rgb * (facing * strength);
        ambient += light.ambient.rgb * strength;
        if (facing > 0 && specularMaterial.w > 0) {
            const float halfAngle = saturate(dot(normal, UnitDirection(direction + view)));
            highlight += light.specular.rgb * (pow(halfAngle, specularMaterial.w) * strength);
        }
    }
    illumination = diffuse * lerp(diffuseMaterial.rgb, vertexColor, diffuseMaterial.w) +
                   ambient * lerp(ambientMaterial.rgb, vertexColor, ambientMaterial.w);
    highlight = saturate(highlight * specularMaterial.rgb);
}

FragmentInput VSMain(VertexInput input)
{
    FragmentInput output;
    float4 position = mul(localToClip, float4(input.position, 1));
    if (displayMode.x > 0.5) {
        float4 display = mul(displayProjection, float4(position.xy, 0, position.w));
        display.z = display.w * (position.z / max(position.w, 0.0001));
        position = display;
    }
    output.position = position;
    output.color = input.color.bgra;
    const float4 worldPosition = mul(localToWorld, float4(input.position, 1));
    const float3 worldNormal = UnitDirection(mul((float3x3)normalToWorld, input.normal));
    const float3 eyeSpacePosition = mul(worldToCamera, worldPosition).xyz;
    const float3 eyeSpaceNormal = mul((float3x3)worldToCamera, worldNormal);
    output.fogDepth = max(eyeSpacePosition.z, 0.0);
    output.projectorUV = 0;
    if (projectionParameters.x > 0) {
        const float4 projected = mul(worldToProjector, worldPosition);
        output.projectorUV = float3(projected.xy, projectionParameters.y > 0 ? projected.z : 1.0);
    }
    CalculateLighting(worldPosition.xyz, worldNormal, output.color.rgb, output.illumination, output.highlight);
    [unroll]
    for (uint i = 0; i < 4; ++i) {
        const uint uvSource = stages[i].state.y;
        float4 coordinate;
        switch (uvSource) {
        // Generated coordinates are inputs to the authored texture transform.
        // Angle attenuation uses its translation to select a row in the alpha ramp.
        case 0x10000: coordinate = float4(eyeSpaceNormal, 1); break;
        case 0x20000: coordinate = float4(eyeSpacePosition, 1); break;
        case 0x30000: coordinate = float4(reflect(UnitDirection(eyeSpacePosition), eyeSpaceNormal), 1); break;
        default: coordinate = float4(input.uv[min(uvSource, 7u)], 1); break;
        }
        output.uv[i] = mul(stages[i].uvTransform, coordinate).xyz;
    }
    if (displayMode.z > 0.5)
        output.uv[0] = float3(input.position.xy, 0);
    return output;
}

float4 PSMain(FragmentInput input) : SV_Target
{
    if (displayMode.z > 0.5) {
        const float edge = smoothstep(0.45, 1.05, length(input.uv[0].xy));
        return float4(0, 0, 0, materialColor.a * edge);
    }
    const uint baseFlags = stages[0].state.x;
    float4 color = float4(1, 1, 1, 1);
    float vertexAlpha = (baseFlags & kBlendInvertVtxAlpha) ? 1.0 - input.color.a : input.color.a;
    if (displayMode.y > 0.5 || (baseFlags & kBlendNoVtxAlpha))
        vertexAlpha = 1.0;
    const float diffuseAlpha = vertexAlpha * materialColor.a;
    color.a = diffuseAlpha;
    [unroll]
    for (uint i = 0; i < 4; ++i) {
        if (i < (uint)parameters.x && stages[i].state.z != 0) {
            const uint flags = stages[i].state.x;
            float4 texel = stages[i].state.w != 0 ?
                environmentMaps[i].Sample(samplers[i], input.uv[i]) : textures[i].Sample(samplers[i], input.uv[i].xy);
            if (flags & kBlendInvertColor)
                texel.rgb = 1.0 - texel.rgb;
            const float textureAlpha = texel.a;
            if (flags & kBlendInvertAlpha)
                texel.a = 1.0 - textureAlpha;
            if (flags & kBlendNoTexAlpha)
                texel.a = 1.0;
            if (i == 0) {
                color.a *= texel.a;
                if (!(flags & kBlendNoTexColor))
                    color.rgb = texel.rgb;
            } else {
                if (!(flags & kBlendNoTexColor)) {
                    switch (flags & kBlendMask) {
                    case kBlendAlpha:
                    case kBlendDetail:
                        color.rgb = (flags & kBlendInvertAlpha) ?
                            texel.rgb + textureAlpha * color.rgb : lerp(color.rgb, texel.rgb, textureAlpha);
                        break;
                    case kBlendMult: color.rgb *= texel.rgb; break;
                    case kBlendAdd: color.rgb += texel.rgb; break;
                    case kBlendDot3: color.rgb = dot(2.0 * color.rgb - 1.0, 2.0 * texel.rgb - 1.0); break;
                    case kBlendAddSigned: color.rgb += texel.rgb - 0.5; break;
                    case kBlendAddSigned2X: color.rgb = 2.0 * (color.rgb + texel.rgb - 0.5); break;
                    default: color.rgb = texel.rgb; break;
                    }
                }
                const uint alphaOp = flags & (kBlendAlphaMult | kBlendAlphaAdd);
                if (alphaOp == kBlendAlphaMult)
                    color.a *= texel.a;
                else if (alphaOp == kBlendAlphaAdd)
                    color.a += texel.a;
                else if (alphaOp != 0 && i == 1 && parameters.x == 2 &&
                         (stages[0].state.z == 0 || (baseFlags & kBlendNoTexAlpha)))
                    color.a *= texel.a;
            }
            color = saturate(color);
        }
    }
    clip(color.a - parameters.z);
    const float3 vertexColor = lerp(float3(1, 1, 1), input.color.rgb, parameters.y);
    color.rgb *= saturate(materialColor.rgb + vertexColor * preshade.rgb + input.illumination);
    color.rgb = saturate(color.rgb + input.highlight);
    if (projectionParameters.x > 0) {
        const float divisor = input.projectorUV.z;
        clip(divisor - 0.0001);
        const float2 uv = input.projectorUV.xy / max(divisor, 0.0001);
        clip(min(uv, 1.0 - uv));
        color.rgb *= projectorTexture.Sample(projectorSampler, uv).rgb;
    }
    if (fogColor.w != 0) {
        float visibility;
        if (fogColor.w == 1) {
            visibility = (fogParameters.y - input.fogDepth) / (fogParameters.y - fogParameters.x);
        } else {
            const float distance = input.fogDepth * fogParameters.z;
            visibility = exp(fogColor.w == 3 ? -distance * distance : -distance);
        }
        color.rgb = lerp(fogColor.rgb, color.rgb, saturate(visibility));
    }
    return color;
}
)";

struct SceneVertex
{
    float fPosition[3];
    uint32_t fDiffuse;
    float fUV[kUVChannels][3];
    float fNormal[3];
};

struct TextureStage
{
    float fUVTransform[4][4];
    uint32_t fState[4];
};

struct SceneLight
{
    float fPosition[4];
    float fDirection[4];
    float fAttenuation[4];
    float fDiffuse[4];
    float fAmbient[4];
    float fSpecular[4];
};

struct DrawConstants
{
    float fLocalToClip[4][4];
    float fDisplayProjection[4][4];
    float fMaterialColor[4];
    float fPreshade[4];
    float fParameters[4];
    float fDisplayMode[4];
    TextureStage fStages[kTextureStages];
    float fLocalToWorld[4][4];
    float fNormalToWorld[4][4];
    float fCameraPosition[4];
    float fDiffuseMaterial[4];
    float fAmbientMaterial[4];
    float fSpecularMaterial[4];
    SceneLight fLights[kSceneLights];
    float fWorldToCamera[4][4];
    float fFogColor[4];
    float fFogParameters[4];
    float fWorldToProjector[4][4];
    float fProjectionParameters[4];
};

bool CheckResult(HRESULT result, const char* operation)
{
    if (SUCCEEDED(result))
        return true;
    hsStatusMessageF("D3D11 scene: {} failed ({}).", operation, result);
    return false;
}

struct WaveShaderEntry
{
    plShaderID::ID fID;
    const char* fEntry;
};

#include "WaveShaders.generated.h"

struct WaveConstants
{
    std::array<std::array<float, 4>, 64> fRegisters{};
    float fFogColor[4]{};
    float fAlphaTest[4]{ -1.f, 0.f, 0.f, 0.f };
};

ComPtr<ID3DBlob> CompileShader(const char* entry, const char* profile,
                              const char* source = kSceneShader, size_t size = sizeof(kSceneShader) - 1)
{
    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    const HRESULT result = D3DCompile(source, size, "Plasma scene", nullptr,
                                      nullptr, entry, profile, D3DCOMPILE_ENABLE_STRICTNESS, 0,
                                      &shader, &errors);
    if (!CheckResult(result, entry) && errors)
        hsStatusMessage(static_cast<const char*>(errors->GetBufferPointer()));
    return shader;
}
}

struct plDX11Pipeline::Impl
{
    struct Geometry
    {
        plKey fOwner;
        ComPtr<ID3D11Buffer> fVertices;
        ComPtr<ID3D11Buffer> fIndices;
        uint32_t fVertexCount{ 0 };
        uint32_t fIndexCount{ 0 };
        size_t fUVCount{ 0 };
        uint64_t fLastFrame{ 0 };
        uint64_t fUploadFrame{ 0 };
        bool fDynamic{ false };
        bool fWorldSpace{ false };
    };

    struct Texture
    {
        plKey fOwner;
        ComPtr<ID3D11ShaderResourceView> fView;
        uint64_t fLastFrame{ 0 };
        uint64_t fImageRevision{ 0 };
    };

    struct RenderTexture
    {
        plKey fOwner;
        ComPtr<ID3D11ShaderResourceView> fView;
        std::array<ComPtr<ID3D11RenderTargetView>, 6> fFaces;
        ComPtr<ID3D11DepthStencilView> fDepth;
    };

    struct ClothingDraw
    {
        plMipmap* fTexture;
        hsColorRGBA fTint;
        std::array<float, 4> fRect;
        bool fBlend;

        bool operator==(const ClothingDraw& other) const
        {
            return fTexture == other.fTexture && fTint == other.fTint && fRect == other.fRect &&
                fBlend == other.fBlend;
        }
    };

    ComPtr<ID3D11Device> fDevice;
    ComPtr<ID3D11DeviceContext> fContext;
    ComPtr<ID3D11VertexShader> fVertexShader;
    ComPtr<ID3D11PixelShader> fPixelShader;
    ComPtr<ID3D11InputLayout> fLayout;
    ComPtr<ID3D11Buffer> fConstants;
    ComPtr<ID3D11Buffer> fWaveVertexConstants;
    ComPtr<ID3D11Buffer> fWavePixelConstants;
    std::unordered_map<plShaderID::ID, ComPtr<ID3D11VertexShader>> fWaveVertexShaders;
    std::unordered_map<plShaderID::ID, ComPtr<ID3D11PixelShader>> fWavePixelShaders;
    ComPtr<ID3D11Buffer> fCursor;
    ComPtr<ID3D11Buffer> fTeleportArc;
    ComPtr<ID3D11Buffer> fTeleportWarning;
    ComPtr<ID3D11Buffer> fTeleportLadder;
    ComPtr<ID3D11Buffer> fTeleportSwim;
    ComPtr<ID3D11Buffer> fClothingQuad;
    ComPtr<ID3D11DepthStencilView> fDepth;
    ComPtr<ID3D11Texture2D> fMultisampleColor;
    ComPtr<ID3D11RenderTargetView> fMultisampleTarget;
    ComPtr<ID3D11DepthStencilView> fMultisampleDepth;
    ComPtr<ID3D11RenderTargetView> fPuzzleTarget;
    ComPtr<ID3D11ShaderResourceView> fPuzzleImage;
    DXGI_FORMAT fResolveFormat{ DXGI_FORMAT_UNKNOWN };
    uint32_t fEyeWidth{ 0 };
    uint32_t fEyeHeight{ 0 };
    UINT fRequestedSamples{ 1 };
    UINT fAppliedRequest{ 0 };
    UINT fAnisotropy{ 1 };
    std::array<std::array<ComPtr<ID3D11RasterizerState>, 3>, 2> fRasterizers;
    std::unordered_map<uint32_t, ComPtr<ID3D11BlendState>> fMaterialBlends;
    ComPtr<ID3D11BlendState> fClothingBlend;
    ComPtr<ID3D11RenderTargetView> fClothingTarget;
    ComPtr<ID3D11ShaderResourceView> fClothingAtlas;
    const hsGMaterial* fClothingMaterial{ nullptr };
    uint32_t fClothingSize{ 0 };
    bool fClothingComplete{ false };
    bool fLoggedClothingBaseFailure{ false };
    std::vector<ClothingDraw> fClothingDraws;
    std::array<ComPtr<ID3D11DepthStencilState>, 4> fDepthStates;
    std::array<ComPtr<ID3D11SamplerState>, 4> fSamplers;
    std::unordered_map<const plIcicle*, Geometry> fGeometry;
    std::unordered_map<const plBitmap*, Texture> fTextures;
    std::unordered_map<const plBitmap*, Texture> fDataTextures;
    std::unordered_map<const plRenderTarget*, RenderTexture> fRenderTextures;
    std::unordered_set<const hsGMaterial*> fEvaluatedMaterials;
    std::unordered_set<const plSpan*> fHiddenAvatarSpans;
    uint64_t fFrame{ 0 };
    double fFrameTime{ 0 };
    uint32_t fDrawCalls{ 0 };
    const plRenderTarget* fActiveRenderTexture{ nullptr };
    bool fDrawingTransferTexture{ false };
    const hsMatrix44* fDisplayProjection{ nullptr };
    bool fLoggedSkinning{ false };
    std::unordered_set<ST::string> fLoggedParticles;
    std::unordered_set<ST::string> fLoggedWaves;
    std::unordered_set<ST::string> fLoggedRenderTextures;
    bool fLoggedLayering{ false };
    bool fLoggedLightmap{ false };
    bool fLoggedLighting{ false };
    bool fLoggedProjection{ false };
    bool fLoggedFog{ false };
    bool fLoggedCubemap{ false };
    bool fLoggedDynamicUpdate{ false };
    bool fLegacyColor{ false };

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t width, uint32_t height,
                    bool legacyColor)
    {
        fDevice = device;
        fContext = context;
        fLegacyColor = legacyColor;
        fEyeWidth = width;
        fEyeHeight = height;
        auto vertexShader = CompileShader("VSMain", "vs_4_0");
        auto pixelShader = CompileShader("PSMain", "ps_4_0");
        if (!vertexShader || !pixelShader)
            return false;

        D3D11_INPUT_ELEMENT_DESC layout[3 + kUVChannels] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(SceneVertex, fPosition), D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR",    0, DXGI_FORMAT_R8G8B8A8_UNORM,  0, offsetof(SceneVertex, fDiffuse),  D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(SceneVertex, fNormal),   D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        for (UINT i = 0; i < kUVChannels; ++i)
            layout[3 + i] = { "TEXCOORD", i, DXGI_FORMAT_R32G32B32_FLOAT, 0,
                              static_cast<UINT>(offsetof(SceneVertex, fUV) + i * sizeof(SceneVertex::fUV[0])),
                              D3D11_INPUT_PER_VERTEX_DATA, 0 };
        if (!CheckResult(device->CreateVertexShader(vertexShader->GetBufferPointer(), vertexShader->GetBufferSize(), nullptr, &fVertexShader), "CreateVertexShader") ||
            !CheckResult(device->CreatePixelShader(pixelShader->GetBufferPointer(), pixelShader->GetBufferSize(), nullptr, &fPixelShader), "CreatePixelShader") ||
            !CheckResult(device->CreateInputLayout(layout, static_cast<UINT>(std::size(layout)), vertexShader->GetBufferPointer(), vertexShader->GetBufferSize(), &fLayout), "CreateInputLayout"))
            return false;

        D3D11_BUFFER_DESC constants{};
        constants.ByteWidth = sizeof(DrawConstants);
        constants.Usage = D3D11_USAGE_DEFAULT;
        constants.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (!CheckResult(device->CreateBuffer(&constants, nullptr, &fConstants), "CreateBuffer(constants)"))
            return false;
        constants.ByteWidth = sizeof(WaveConstants);
        if (!CheckResult(device->CreateBuffer(&constants, nullptr, &fWaveVertexConstants), "CreateBuffer(wave VS constants)") ||
            !CheckResult(device->CreateBuffer(&constants, nullptr, &fWavePixelConstants), "CreateBuffer(wave PS constants)"))
            return false;

        std::array<SceneVertex, kCursorSegments * 9> cursor{};
        const auto vertex = [](float angle, float radius) {
            return SceneVertex{{std::cos(angle) * radius, std::sin(angle) * radius, 0.f}, 0xffffffffu, {}};
        };
        for (size_t i = 0; i < kCursorSegments; ++i) {
            constexpr float step = 6.2831853f / kCursorSegments;
            const float start = step * static_cast<float>(i);
            const float end = step * static_cast<float>(i + 1);
            const auto outerStart = vertex(start, 1.f);
            const auto outerEnd = vertex(end, 1.f);
            const auto innerStart = vertex(start, .77f);
            const auto innerEnd = vertex(end, .77f);
            const SceneVertex ring[] = {outerStart, outerEnd, innerEnd, outerStart, innerEnd, innerStart};
            std::copy(std::begin(ring), std::end(ring), cursor.begin() + i * 6);
            const size_t disc = kCursorSegments * 6 + i * 3;
            cursor[disc] = vertex(0.f, 0.f);
            cursor[disc + 1] = vertex(start, .50f);
            cursor[disc + 2] = vertex(end, .50f);
        }
        D3D11_BUFFER_DESC cursorBuffer{};
        cursorBuffer.ByteWidth = sizeof(cursor);
        cursorBuffer.Usage = D3D11_USAGE_IMMUTABLE;
        cursorBuffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA cursorData{ cursor.data(), 0, 0 };
        if (!CheckResult(device->CreateBuffer(&cursorBuffer, &cursorData, &fCursor), "CreateBuffer(cursor)"))
            return false;

        D3D11_BUFFER_DESC arcBuffer{};
        arcBuffer.ByteWidth = sizeof(SceneVertex) * kTeleportArcSegments * 6;
        arcBuffer.Usage = D3D11_USAGE_DYNAMIC;
        arcBuffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        arcBuffer.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!CheckResult(device->CreateBuffer(&arcBuffer, nullptr, &fTeleportArc), "CreateBuffer(teleport arc)"))
            return false;

        constexpr auto warningVertex = [](float x, float y) {
            return SceneVertex{ { x, y, 0.f }, 0xffffffffu, {} };
        };
        constexpr SceneVertex warning[] = {
            warningVertex(0.f, 1.f), warningVertex(-1.f, -.7f), warningVertex(1.f, -.7f),
            warningVertex(-.12f, .40f), warningVertex(-.09f, -.16f), warningVertex(.09f, -.16f),
            warningVertex(-.12f, .40f), warningVertex(.09f, -.16f), warningVertex(.12f, .40f),
            warningVertex(-.09f, -.28f), warningVertex(-.09f, -.46f), warningVertex(.09f, -.46f),
            warningVertex(-.09f, -.28f), warningVertex(.09f, -.46f), warningVertex(.09f, -.28f),
        };
        if (!UploadGeometryBuffer(fTeleportWarning, D3D11_BIND_VERTEX_BUFFER, warning, sizeof(warning), false, false))
            return false;

        std::array<SceneVertex, 30> ladder;
        const auto addBar = [&](size_t offset, float left, float bottom, float right, float top) {
            const SceneVertex bar[] = {
                warningVertex(left, bottom), warningVertex(right, bottom), warningVertex(right, top),
                warningVertex(left, bottom), warningVertex(right, top), warningVertex(left, top),
            };
            std::copy(std::begin(bar), std::end(bar), ladder.begin() + offset);
        };
        addBar(0, -.27f, -.43f, -.18f, .43f);
        addBar(6, .18f, -.43f, .27f, .43f);
        for (size_t rung = 0; rung < 3; ++rung) {
            const float height = -.28f + rung * .28f;
            addBar(12 + rung * 6, -.18f, height - .045f, .18f, height + .045f);
        }
        if (!UploadGeometryBuffer(fTeleportLadder, D3D11_BIND_VERTEX_BUFFER,
                                  ladder.data(), sizeof(ladder), false, false))
            return false;

        // Two wave strokes and a rounded peak, in the same billboard
        // space as the ladder marker.
        std::array<SceneVertex, kSwimIconSteps * 18> swimIcons;
        auto nextIconVertex = swimIcons.begin();
        for (unsigned stroke = 0; stroke < 3; ++stroke) {
            const auto height = [stroke](float t) {
                if (stroke == 2) {
                    const float peak = std::sin(hsConstants::pi<float> * t);
                    return -.21f + .55f * peak * peak;
                }
                return .14f - .28f * stroke + .08f * std::sin(4.f * hsConstants::pi<float> * t);
            };
            for (unsigned step = 0; step < kSwimIconSteps; ++step) {
                const float t0 = static_cast<float>(step) / kSwimIconSteps;
                const float t1 = static_cast<float>(step + 1) / kSwimIconSteps;
                const float x0 = -.48f + .96f * t0;
                const float x1 = -.48f + .96f * t1;
                const float y0 = height(t0);
                const float y1 = height(t1);
                constexpr float thickness = .045f;
                const SceneVertex segment[] = {
                    warningVertex(x0, y0 - thickness), warningVertex(x1, y1 - thickness), warningVertex(x1, y1 + thickness),
                    warningVertex(x0, y0 - thickness), warningVertex(x1, y1 + thickness), warningVertex(x0, y0 + thickness),
                };
                nextIconVertex = std::copy(std::begin(segment), std::end(segment), nextIconVertex);
            }
        }
        if (!UploadGeometryBuffer(fTeleportSwim, D3D11_BIND_VERTEX_BUFFER,
                                  swimIcons.data(), sizeof(swimIcons), false, false))
            return false;

        constexpr SceneVertex quad[] = {
            {{ -1.f, -1.f, 0.5f }, 0xffffffffu, {{0.f, 1.f, 0.f}}},
            {{  1.f, -1.f, 0.5f }, 0xffffffffu, {{1.f, 1.f, 0.f}}},
            {{  1.f,  1.f, 0.5f }, 0xffffffffu, {{1.f, 0.f, 0.f}}},
            {{ -1.f, -1.f, 0.5f }, 0xffffffffu, {{0.f, 1.f, 0.f}}},
            {{  1.f,  1.f, 0.5f }, 0xffffffffu, {{1.f, 0.f, 0.f}}},
            {{ -1.f,  1.f, 0.5f }, 0xffffffffu, {{0.f, 0.f, 0.f}}},
        };
        if (!UploadGeometryBuffer(fClothingQuad, D3D11_BIND_VERTEX_BUFFER, quad, sizeof(quad), false, false))
            return false;

        if (!CreateDepth(1, fDepth))
            return false;

        for (size_t bias = 0; bias < fRasterizers.size(); ++bias) {
            for (size_t cull = 0; cull < fRasterizers[bias].size(); ++cull) {
                D3D11_RASTERIZER_DESC rasterizer{};
                rasterizer.FillMode = D3D11_FILL_SOLID;
                rasterizer.CullMode = cull == 0 ? D3D11_CULL_NONE : D3D11_CULL_BACK;
                rasterizer.FrontCounterClockwise = cull == 2;
                rasterizer.DepthClipEnable = TRUE;
                rasterizer.MultisampleEnable = TRUE;
                rasterizer.DepthBias = bias ? -1 : 0;
                rasterizer.SlopeScaledDepthBias = bias ? -1.f : 0.f;
                if (!CheckResult(device->CreateRasterizerState(&rasterizer, &fRasterizers[bias][cull]), "CreateRasterizerState"))
                    return false;
            }
        }

        D3D11_BLEND_DESC blend{};
        auto& target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ONE;
        target.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
                                       D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (!CheckResult(device->CreateBlendState(&blend, &fClothingBlend), "CreateBlendState(clothing)"))
            return false;

        for (size_t i = 0; i < fDepthStates.size(); ++i) {
            D3D11_DEPTH_STENCIL_DESC state{};
            state.DepthEnable = TRUE;
            state.DepthWriteMask = (i & 1) ? D3D11_DEPTH_WRITE_MASK_ZERO : D3D11_DEPTH_WRITE_MASK_ALL;
            state.DepthFunc = (i & 2) ? D3D11_COMPARISON_ALWAYS : D3D11_COMPARISON_LESS_EQUAL;
            if (!CheckResult(device->CreateDepthStencilState(&state, &fDepthStates[i]), "CreateDepthStencilState"))
                return false;
        }
        return CreateSamplers(1);
    }

    bool CreateDepth(UINT samples, ComPtr<ID3D11DepthStencilView>& view, UINT width = 0, UINT height = 0)
    {
        D3D11_TEXTURE2D_DESC depth{};
        depth.Width = width ? width : fEyeWidth;
        depth.Height = height ? height : fEyeHeight;
        depth.MipLevels = 1;
        depth.ArraySize = 1;
        depth.Format = DXGI_FORMAT_D32_FLOAT;
        depth.SampleDesc.Count = samples;
        depth.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
        desc.Format = depth.Format;
        if (samples == 1) {
            desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
            desc.Texture2DArray.ArraySize = 1;
        } else {
            desc.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DMS;
        }
        ComPtr<ID3D11Texture2D> texture;
        return CheckResult(fDevice->CreateTexture2D(&depth, nullptr, &texture), "CreateTexture2D(depth)") &&
            CheckResult(fDevice->CreateDepthStencilView(texture.Get(), &desc, &view), "CreateDepthStencilView");
    }

    bool CreateSamplers(UINT anisotropy)
    {
        decltype(fSamplers) samplers;
        for (size_t i = 0; i < samplers.size(); ++i) {
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = anisotropy > 1 ? D3D11_FILTER_ANISOTROPIC : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.MaxAnisotropy = anisotropy;
            sampler.AddressU = (i & 1) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
            sampler.AddressV = (i & 2) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
            sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sampler.MaxLOD = D3D11_FLOAT32_MAX;
            if (!CheckResult(fDevice->CreateSamplerState(&sampler, &samplers[i]), "CreateSamplerState"))
                return false;
        }
        fSamplers = std::move(samplers);
        fAnisotropy = anisotropy;
        return true;
    }

    void SetGraphicsQuality(int samples, int anisotropy)
    {
        fRequestedSamples = static_cast<UINT>(std::clamp(samples, 1, D3D11_MAX_MULTISAMPLE_SAMPLE_COUNT));
        const auto requestedAnisotropy = static_cast<UINT>(std::clamp(anisotropy, 1, D3D11_REQ_MAXANISOTROPY));
        if (requestedAnisotropy != fAnisotropy && CreateSamplers(requestedAnisotropy))
            hsStatusMessageF("D3D11 stereo: texture anisotropy {}x.", fAnisotropy);
    }

    void UpdateMultisampling(ID3D11RenderTargetView* target)
    {
        if (fAppliedRequest == fRequestedSamples)
            return;
        fAppliedRequest = fRequestedSamples;
        fMultisampleTarget.Reset();
        fMultisampleColor.Reset();
        fMultisampleDepth.Reset();

        UINT effectiveSamples = 1;
        if (fRequestedSamples > 1) {
            D3D11_RENDER_TARGET_VIEW_DESC view{};
            target->GetDesc(&view);
            UINT formatSupport = 0;
            if (SUCCEEDED(fDevice->CheckFormatSupport(view.Format, &formatSupport)) &&
                (formatSupport & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RESOLVE)) {
                D3D11_TEXTURE2D_DESC color{};
                color.Width = fEyeWidth;
                color.Height = fEyeHeight;
                color.MipLevels = 1;
                color.ArraySize = 1;
                color.Format = view.Format;
                color.BindFlags = D3D11_BIND_RENDER_TARGET;
                for (UINT samples = fRequestedSamples; samples > 1; --samples) {
                    UINT colorQuality = 0, depthQuality = 0;
                    if (FAILED(fDevice->CheckMultisampleQualityLevels(color.Format, samples, &colorQuality)) ||
                        FAILED(fDevice->CheckMultisampleQualityLevels(DXGI_FORMAT_D32_FLOAT, samples, &depthQuality)) ||
                        !colorQuality || !depthQuality)
                        continue;

                    color.SampleDesc.Count = samples;
                    ComPtr<ID3D11Texture2D> texture;
                    ComPtr<ID3D11RenderTargetView> rtv;
                    ComPtr<ID3D11DepthStencilView> depth;
                    if (CheckResult(fDevice->CreateTexture2D(&color, nullptr, &texture), "CreateTexture2D(MSAA)") &&
                        CheckResult(fDevice->CreateRenderTargetView(texture.Get(), nullptr, &rtv), "CreateRenderTargetView(MSAA)") &&
                        CreateDepth(samples, depth)) {
                        fMultisampleColor = std::move(texture);
                        fMultisampleTarget = std::move(rtv);
                        fMultisampleDepth = std::move(depth);
                        fResolveFormat = color.Format;
                        effectiveSamples = samples;
                        break;
                    }
                }
            }
        }
        hsStatusMessageF("D3D11 stereo: {}x MSAA (requested {}x).", effectiveSamples, fRequestedSamples);
    }

    void StartFrame()
    {
        ++fFrame;
        fFrameTime = hsTimer::GetSysSeconds();
        fEvaluatedMaterials.clear();
        fHiddenAvatarSpans.clear();
        if (fFrame % 120 != 0)
            return;

        const auto prune = [this](auto& cache) {
            for (auto it = cache.begin(); it != cache.end();) {
                const auto& entry = it->second;
                if (fFrame - entry.fLastFrame > 600 || (entry.fOwner && !entry.fOwner->ObjectIsLoaded()))
                    it = cache.erase(it);
                else
                    ++it;
            }
        };
        prune(fGeometry);
        prune(fTextures);
        prune(fDataTextures);
        // Some reflection maps are captured once per Age. Keep them when
        // they are out of view and release them when their owner unloads.
        for (auto entry = fRenderTextures.begin(); entry != fRenderTextures.end();) {
            const auto& owner = entry->second.fOwner;
            if (!owner || !owner->ObjectIsLoaded())
                entry = fRenderTextures.erase(entry);
            else
                ++entry;
        }
    }

    void BeginView(ID3D11RenderTargetView* target, const plViewTransform& view, const hsColorRGBA& clear)
    {
        UpdateMultisampling(target);
        if (fMultisampleTarget)
            target = fMultisampleTarget.Get();
        auto* depth = GetEyeDepth();
        fDrawCalls = 0;
        const float color[] = { clear.r, clear.g, clear.b, 1.f };
        fContext->OMSetRenderTargets(1, &target, depth);
        fContext->ClearRenderTargetView(target, color);
        fContext->ClearDepthStencilView(depth, D3D11_CLEAR_DEPTH, 1.f, 0);
        const D3D11_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(view.GetViewPortWidth()),
                                      static_cast<float>(view.GetViewPortHeight()), 0.f, 1.f };
        fContext->RSSetViewports(1, &viewport);
        BindShaders();
    }

    ID3D11DepthStencilView* GetEyeDepth() const
    {
        return fMultisampleDepth ? fMultisampleDepth.Get() : fDepth.Get();
    }

    void ResolveEye(ID3D11RenderTargetView* target)
    {
        if (!fMultisampleColor)
            return;
        D3D11_RENDER_TARGET_VIEW_DESC view{};
        target->GetDesc(&view);
        ComPtr<ID3D11Resource> image;
        target->GetResource(&image);
        // The OpenXR image has one mip level and one array slice per eye.
        const UINT slice = view.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY
            ? view.Texture2DArray.FirstArraySlice : 0;
        fContext->ResolveSubresource(image.Get(), slice, fMultisampleColor.Get(), 0, fResolveFormat);
    }

    void BindShaders()
    {
        fContext->RSSetState(fRasterizers[0][0].Get());
        fContext->IASetInputLayout(fLayout.Get());
        fContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        fContext->VSSetShader(fVertexShader.Get(), nullptr, 0);
        fContext->PSSetShader(fPixelShader.Get(), nullptr, 0);
        ID3D11Buffer* constants = fConstants.Get();
        fContext->VSSetConstantBuffers(0, 1, &constants);
        fContext->PSSetConstantBuffers(0, 1, &constants);
    }

    static void SkinVertex(const plDrawableSpans& drawable, const plIcicle& span,
                           const plAccessTriSpan& vertices, uint32_t index, hsPoint3& position, hsVector3& normal)
    {
        const hsPoint3 localPosition = position;
        const hsVector3 localNormal = normal;
        position.Set(0.f, 0.f, 0.f);
        normal.Set(0.f, 0.f, 0.f);
        const int weightCount = vertices.NumWeights();
        uint32_t bones = vertices.HasWgtIndex() ? vertices.WgtIndices(index) : (1u << 8);
        float weightSum = 0.f;

        for (int i = 0; i <= weightCount; ++i) {
            const float weight = i == weightCount ? 1.f - weightSum : vertices.Weight(index, i);
            const uint32_t bone = bones & 0xffu;
            if (weight != 0.f) {
                // Legacy shared palettes may count only the bones in fNumMatrices.
                // Packed indices include slot zero, which uses the span transform.
                const size_t paletteIndex = static_cast<size_t>(span.fBaseMatrix) + bone;
                const hsMatrix44& transform = bone && paletteIndex < drawable.GetNumPaletteMatrices()
                    ? drawable.GetPaletteMatrix(static_cast<int>(paletteIndex)) : span.fLocalToWorld;
                position += (transform * localPosition) * weight;
                normal += (transform * localNormal) * weight;
            }
            weightSum += weight;
            bones >>= 8;
        }
    }

    bool UploadGeometryBuffer(ComPtr<ID3D11Buffer>& buffer, UINT binding, const void* data,
                              UINT byteCount, bool dynamic, bool reuse)
    {
        if (reuse && buffer) {
            fContext->UpdateSubresource(buffer.Get(), 0, nullptr, data, 0, 0);
            return true;
        }
        D3D11_BUFFER_DESC description{};
        description.ByteWidth = byteCount;
        description.Usage = dynamic ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE;
        description.BindFlags = binding;
        D3D11_SUBRESOURCE_DATA source{ data, 0, 0 };
        return CheckResult(fDevice->CreateBuffer(&description, &source, buffer.ReleaseAndGetAddressOf()),
                           "CreateBuffer(geometry)");
    }

    Geometry* GetGeometry(plDrawableSpans* drawable, const plIcicle& span, uint32_t index)
    {
        auto& geometry = fGeometry[&span];
        const bool isVolatile = (span.fProps & plSpan::kPropVolatile) ||
            drawable->GetNativeProperty(plDrawable::kPropVolatile);
        const bool usesBones = span.fNumMatrices > 1;
        const bool particle = (span.fTypeMask & plSpan::kParticleSpan) != 0;
        const bool dynamic = isVolatile || usesBones || particle;
        if (geometry.fOwner != drawable->GetKey())
            geometry = {};
        geometry.fOwner = drawable->GetKey();
        geometry.fLastFrame = fFrame;
        if (geometry.fVertices && geometry.fIndices && geometry.fDynamic == dynamic &&
            (!dynamic || (!particle && geometry.fUploadFrame == fFrame)))
            return &geometry;

        plAccessGeometry access;
        plAccessSpan data;
        access.OpenRO(drawable, index, data, false);
        if (!data.HasAccessTri())
            return nullptr;
        const auto& triangles = data.AccessTri();
        if (!triangles.HasPositions() || !triangles.VertCount() || !triangles.TriCount())
            return nullptr;
        const bool skinned = usesBones && triangles.HasWeights();
        const size_t uvCount = triangles.HasUVWs() ? std::min<size_t>(triangles.NumUVWs(), kUVChannels) : 0;

        std::vector<SceneVertex> vertices(triangles.VertCount());
        for (uint32_t i = 0; i < triangles.VertCount(); ++i) {
            hsPoint3 position = triangles.Position(i);
            hsVector3 normal = triangles.HasNormals() ? triangles.Normal(i) : hsVector3(0.f, 0.f, 0.f);
            if (skinned)
                SkinVertex(*drawable, span, triangles, i, position, normal);
            auto& vertex = vertices[i];
            vertex = { { position.fX, position.fY, position.fZ },
                       triangles.HasDiffuse() ? triangles.Diffuse32(i) : 0xffffffffu, {},
                       { normal.fX, normal.fY, normal.fZ } };
            for (uint32_t uv = 0; uv < uvCount; ++uv) {
                const auto& value = triangles.UVW(i, uv);
                vertex.fUV[uv][0] = value.fX;
                vertex.fUV[uv][1] = value.fY;
                vertex.fUV[uv][2] = value.fZ;
            }
        }

        std::vector<uint16_t> indices(triangles.TriCount() * 3);
        for (size_t i = 0; i < indices.size(); ++i) {
            const uint32_t vertex = triangles.fTris[i] - span.fVStartIdx;
            if (vertex >= vertices.size())
                return nullptr;
            indices[i] = static_cast<uint16_t>(vertex);
        }

        const bool reuse = dynamic && geometry.fDynamic;
        if (!UploadGeometryBuffer(geometry.fVertices, D3D11_BIND_VERTEX_BUFFER, vertices.data(),
                                  static_cast<UINT>(vertices.size() * sizeof(SceneVertex)), dynamic,
                                  reuse && geometry.fVertexCount == vertices.size()))
            return nullptr;
        if (!UploadGeometryBuffer(geometry.fIndices, D3D11_BIND_INDEX_BUFFER, indices.data(),
                                  static_cast<UINT>(indices.size() * sizeof(uint16_t)), dynamic,
                                  reuse && geometry.fIndexCount == indices.size()))
            return nullptr;

        geometry.fVertexCount = static_cast<uint32_t>(vertices.size());
        geometry.fIndexCount = static_cast<uint32_t>(indices.size());
        geometry.fUVCount = uvCount;
        geometry.fUploadFrame = fFrame;
        geometry.fDynamic = dynamic;
        geometry.fWorldSpace = skinned;
        return &geometry;
    }

    DXGI_FORMAT GetTextureFormat(const plMipmap& bitmap, uint32_t& blockBytes, bool linearData) const
    {
        const bool linear = fLegacyColor || linearData;
        blockBytes = 0;
        if (bitmap.IsCompressed()) {
            switch (bitmap.fDirectXInfo.fCompressionType) {
            case plBitmap::DirectXInfo::kDXT1:
                blockBytes = 8;
                return linear ? DXGI_FORMAT_BC1_UNORM : DXGI_FORMAT_BC1_UNORM_SRGB;
            case plBitmap::DirectXInfo::kDXT5:
                blockBytes = 16;
                return linear ? DXGI_FORMAT_BC3_UNORM : DXGI_FORMAT_BC3_UNORM_SRGB;
            }
        } else if (bitmap.GetPixelSize() == 32) {
            const bool hasAlpha = (bitmap.GetFlags() & (plBitmap::kAlphaChannelFlag | plBitmap::kAlphaBitFlag)) != 0;
            if (linear)
                return hasAlpha ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM;
            return hasAlpha ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
        }
        return DXGI_FORMAT_UNKNOWN;
    }

    static void DrawVROptionsIcon(plMipmap& atlas)
    {
        uint32_t pitch;
        auto* pixels = atlas.GetLevelPtr(0, nullptr, nullptr, &pitch);
        const int scale = 512 / atlas.GetWidth();
        const int left = (163 + scale - 1) / scale;
        const int right = 217 / scale;
        const int top = (23 + scale - 1) / scale;
        const int bottom = 73 / scale;
        // Replace the filmstrip silhouette with the unused blue tile's interior,
        // keeping the frame at either authored texture quality.
        for (int y = top; y < bottom; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(pixels + y * pitch);
            const auto* blank = reinterpret_cast<const uint32_t*>(pixels + (y + 179 / scale) * pitch);
            std::copy_n(blank + left + 249 / scale, right - left, row + left);
            const int height = y * scale - 48;
            for (int x = left; x < right; ++x) {
                const int side = std::abs(x * scale - 189);
                const bool visor = side <= 20 && height >= -12 && height <= 11 &&
                    (side <= 17 || (height >= -9 && height <= 8));
                const bool strap = side > 20 && side <= 22 && height >= -6 && height <= 4;
                const bool nose = side + 2 * (11 - height) <= 8;
                const bool lens = (side - 9) * (side - 9) + (height + 1) * (height + 1) < 20;
                if ((visor || strap) && !nose && !lens)
                    row[x] = 0xffffffff;
            }
        }
    }

    ComPtr<ID3D11ShaderResourceView> UploadTexture(plBitmap* bitmap, bool linearData)
    {
        const auto* cube = plCubicEnvironmap::ConvertNoRef(bitmap);
        std::array<plMipmap*, 6> faces{ plMipmap::ConvertNoRef(bitmap) };
        const size_t faceCount = cube ? faces.size() : 1;
        if (cube) {
            // D3D11 array slice order is +X, -X, +Y, -Y, +Z, -Z.
            faces = { cube->GetFace(plCubicEnvironmap::kRightFace), cube->GetFace(plCubicEnvironmap::kLeftFace),
                      cube->GetFace(plCubicEnvironmap::kTopFace), cube->GetFace(plCubicEnvironmap::kBottomFace),
                      cube->GetFace(plCubicEnvironmap::kFrontFace), cube->GetFace(plCubicEnvironmap::kBackFace) };
        }
        std::unique_ptr<plMipmap> optionsAtlas;
        if (faces[0] && faces[0]->GetWidth() == faces[0]->GetHeight() &&
            (faces[0]->GetWidth() == 512 || faces[0]->GetWidth() == 256) &&
            bitmap->GetKeyName().compare_i("xoptionsguicomponents*40#0.hsm") == 0 && faces[0]->IsCompressed() &&
            faces[0]->fDirectXInfo.fCompressionType == plBitmap::DirectXInfo::kDXT1) {
            optionsAtlas.reset(hsCodecManager::Instance().CreateUncompressedMipmap(faces[0], hsCodecManager::k32BitDepth));
            if (optionsAtlas && optionsAtlas->GetPixelSize() == 32) {
                DrawVROptionsIcon(*optionsAtlas);
                faces[0] = optionsAtlas.get();
                hsStatusMessageF("D3D11 scene: applied the VR Options icon to the {}px UI atlas.", faces[0]->GetWidth());
            } else {
                optionsAtlas.reset();
            }
        }
        const auto* first = faces[0];
        if (!first || !first->GetNumLevels())
            return {};
        uint32_t blockBytes = 0;
        const DXGI_FORMAT format = GetTextureFormat(*first, blockBytes, linearData);
        if (format == DXGI_FORMAT_UNKNOWN)
            return {};

        UINT mipLevels = 0;
        std::vector<D3D11_SUBRESOURCE_DATA> levels;
        for (size_t face = 0; face < faceCount; ++face) {
            auto* image = faces[face];
            uint32_t faceBlockBytes;
            if (!image || !image->GetImage() || image->GetWidth() != first->GetWidth() ||
                image->GetHeight() != first->GetHeight() || image->GetNumLevels() != first->GetNumLevels() ||
                GetTextureFormat(*image, faceBlockBytes, linearData) != format)
                return {};
            const uint8_t levelCount = optionsAtlas ? 1 : image->GetNumLevels();
            for (uint8_t i = 0; i < levelCount; ++i) {
                uint32_t width, height, pitch;
                const void* data = image->GetLevelPtr(i, &width, &height, &pitch);
                // Plasma stores non-block-aligned tail levels as uncompressed pixels.
                if (blockBytes && ((width | height) & 3))
                    break;
                if (blockBytes)
                    pitch = (width / 4) * blockBytes;
                levels.push_back({ data, pitch, 0 });
            }
            if (face == 0)
                mipLevels = static_cast<UINT>(levels.size());
        }
        if (!mipLevels)
            return {};

        D3D11_TEXTURE2D_DESC description{};
        description.Width = first->GetWidth();
        description.Height = first->GetHeight();
        description.MipLevels = mipLevels;
        description.ArraySize = static_cast<UINT>(faceCount);
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Usage = plDynamicTextMap::ConvertNoRef(bitmap) ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (cube)
            description.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        ComPtr<ID3D11Texture2D> texture;
        if (!CheckResult(fDevice->CreateTexture2D(&description, levels.data(), &texture), "CreateTexture2D(material)"))
            return {};
        ComPtr<ID3D11ShaderResourceView> view;
        D3D11_SHADER_RESOURCE_VIEW_DESC viewDesc{};
        viewDesc.Format = format;
        viewDesc.ViewDimension = cube ? D3D11_SRV_DIMENSION_TEXTURECUBE : D3D11_SRV_DIMENSION_TEXTURE2D;
        if (cube)
            viewDesc.TextureCube.MipLevels = mipLevels;
        else
            viewDesc.Texture2D.MipLevels = mipLevels;
        CheckResult(fDevice->CreateShaderResourceView(texture.Get(), &viewDesc, &view), "CreateShaderResourceView");
        return view;
    }

    bool RefreshDynamicTexture(Texture& texture, const plDynamicTextMap& map, bool linearData)
    {
        if (!texture.fView || !map.GetImage())
            return false;

        ComPtr<ID3D11Resource> resource;
        texture.fView->GetResource(&resource);
        ComPtr<ID3D11Texture2D> image;
        if (FAILED(resource.As(&image)))
            return false;
        D3D11_TEXTURE2D_DESC desc{};
        image->GetDesc(&desc);
        uint32_t blockBytes;
        if (desc.Width != map.GetWidth() || desc.Height != map.GetHeight() ||
            desc.Format != GetTextureFormat(map, blockBytes, linearData))
            return false;
        fContext->UpdateSubresource(image.Get(), 0, nullptr, map.GetImage(), map.GetRowBytes(), 0);
        return true;
    }

    RenderTexture* GetRenderTexture(plRenderTarget* target, bool create)
    {
        auto entry = fRenderTextures.find(target);
        if (entry != fRenderTextures.end()) {
            if (entry->second.fOwner == target->GetKey())
                return &entry->second;
            fRenderTextures.erase(entry);
        }
        if (!create)
            return nullptr;

        const bool cube = plCubicRenderTarget::ConvertNoRef(target) != nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = target->GetWidth();
        desc.Height = target->GetHeight();
        desc.MipLevels = 1;
        desc.ArraySize = cube ? 6 : 1;
        desc.Format = cube && !fLegacyColor ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = cube ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0;

        RenderTexture output;
        ComPtr<ID3D11Texture2D> image;
        if (!CheckResult(fDevice->CreateTexture2D(&desc, nullptr, &image), "CreateTexture2D(wave target)") ||
            !CheckResult(fDevice->CreateShaderResourceView(image.Get(), nullptr, &output.fView), "CreateShaderResourceView(wave target)"))
            return nullptr;
        const float clear[4]{};
        for (UINT i = 0; i < desc.ArraySize; ++i) {
            D3D11_RENDER_TARGET_VIEW_DESC face{};
            face.Format = desc.Format;
            face.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
            face.Texture2DArray.FirstArraySlice = i;
            face.Texture2DArray.ArraySize = 1;
            if (!CheckResult(fDevice->CreateRenderTargetView(image.Get(), &face, &output.fFaces[i]), "CreateRenderTargetView(wave target)"))
                return nullptr;
            fContext->ClearRenderTargetView(output.fFaces[i].Get(), clear);
        }
        if (cube && !CreateDepth(1, output.fDepth, desc.Width, desc.Height))
            return nullptr;
        output.fOwner = target->GetKey();
        return &fRenderTextures.emplace(target, std::move(output)).first->second;
    }

    ID3D11ShaderResourceView* GetBitmapTexture(plBitmap* bitmap, bool linearData = false)
    {
        if (!bitmap)
            return nullptr;
        if (auto* target = plRenderTarget::ConvertNoRef(bitmap)) {
            if (target == fActiveRenderTexture)
                return nullptr;
            const auto* texture = GetRenderTexture(target, false);
            return texture ? texture->fView.Get() : nullptr;
        }
        auto& cache = linearData && !fLegacyColor ? fDataTextures : fTextures;
        auto [entry, inserted] = cache.try_emplace(bitmap);
        auto& texture = entry->second;
        auto* dynamicMap = plDynamicTextMap::ConvertNoRef(bitmap);
        if (dynamicMap && !dynamicMap->IsValid()) {
            texture.fView.Reset();
            texture.fLastFrame = fFrame;
            return nullptr;
        }
        if (inserted || texture.fOwner != bitmap->GetKey()) {
            texture.fOwner = bitmap->GetKey();
            texture.fView = UploadTexture(bitmap, linearData);
        } else if (dynamicMap && texture.fImageRevision != dynamicMap->GetImageRevision()) {
            if (!RefreshDynamicTexture(texture, *dynamicMap, linearData))
                texture.fView = UploadTexture(bitmap, linearData);
            if (texture.fView && !fLoggedDynamicUpdate) {
                hsStatusMessageF("D3D11 scene: refreshed dynamic texture {}.", dynamicMap->GetKeyName());
                fLoggedDynamicUpdate = true;
            }
        }
        if (dynamicMap)
            texture.fImageRevision = dynamicMap->GetImageRevision();
        texture.fLastFrame = fFrame;
        return texture.fView.Get();
    }

    bool PrepareAvatarOutfit(const plClothingOutfit* outfit)
    {
        auto* clothing = plClothingMgr::GetClothingMgr();
        const auto* layout = outfit && outfit->fBase && clothing
            ? clothing->GetLayout(outfit->fBase->fLayoutName) : nullptr;
        if (!layout || !layout->fOrigWidth || !outfit->fBase->fBaseTexture || !outfit->fMaterial) {
            fClothingMaterial = nullptr;
            if (outfit && !fLoggedClothingBaseFailure) {
                hsStatusMessage("D3D11 clothing: outfit layout, base texture, or material unavailable.");
                fLoggedClothingBaseFailure = true;
            }
            return false;
        }

        const uint32_t size = layout->fOrigWidth;
        const float unit = 2.f / static_cast<float>(size);
        std::vector<ClothingDraw> draws{ { outfit->fBase->fBaseTexture, { 1.f, 1.f, 1.f, 1.f },
                                          { -1.f, -1.f, 2.f, 2.f }, false } };
        for (auto* item : outfit->GetItemList()) {
            for (size_t i = 0; i < item->fElements.size() && i < item->fTextures.size(); ++i) {
                const auto* element = item->fElements[i];
                if (!element || !item->fTextures[i])
                    continue;
                const std::array<float, 4> rect{ element->fXPos * unit - 1.f,
                                                1.f - (element->fYPos + element->fHeight) * unit,
                                                element->fWidth * unit, element->fHeight * unit };
                for (uint8_t layer = 0; layer < plClothingElement::kLayerMax; ++layer) {
                    auto* texture = item->fTextures[i][layer];
                    if (!texture)
                        continue;
                    auto tint = outfit->GetItemTint(item, layer);
                    if (layer >= plClothingElement::kLayerSkinBlend1 && layer <= plClothingElement::kLayerSkinLast)
                        tint.a = outfit->fSkinBlends[layer - plClothingElement::kLayerSkinBlend1];
                    if (tint.a > 0.f || layer == plClothingElement::kLayerBase)
                        draws.push_back({ texture, tint, rect, layer != plClothingElement::kLayerBase });
                }
            }
        }

        if (fClothingMaterial == outfit->fMaterial && fClothingSize == size && fClothingDraws == draws)
            return fClothingComplete;
        if (!GetBitmapTexture(draws.front().fTexture)) {
            fClothingMaterial = nullptr;
            if (!fLoggedClothingBaseFailure) {
                const auto* bitmap = draws.front().fTexture;
                hsStatusMessageF("D3D11 clothing: could not upload base texture ({} bpp, compression {}).",
                                 bitmap->GetPixelSize(), bitmap->fCompressionType);
                fLoggedClothingBaseFailure = true;
            }
            return false;
        }
        fLoggedClothingBaseFailure = false;

        if (!fClothingAtlas || fClothingSize != size) {
            D3D11_TEXTURE2D_DESC description{};
            description.Width = size;
            description.Height = size;
            description.MipLevels = 1;
            description.ArraySize = 1;
            description.Format = fLegacyColor ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            description.SampleDesc.Count = 1;
            description.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> texture;
            ComPtr<ID3D11RenderTargetView> target;
            ComPtr<ID3D11ShaderResourceView> atlas;
            if (!CheckResult(fDevice->CreateTexture2D(&description, nullptr, &texture), "CreateTexture2D(clothing)") ||
                !CheckResult(fDevice->CreateRenderTargetView(texture.Get(), nullptr, &target), "CreateRenderTargetView(clothing)") ||
                !CheckResult(fDevice->CreateShaderResourceView(texture.Get(), nullptr, &atlas), "CreateShaderResourceView(clothing)")) {
                fClothingMaterial = nullptr;
                return false;
            }
            fClothingTarget = std::move(target);
            fClothingAtlas = std::move(atlas);
            fClothingSize = size;
        }

        ID3D11RenderTargetView* target = fClothingTarget.Get();
        fContext->OMSetRenderTargets(1, &target, nullptr);
        const D3D11_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(size), static_cast<float>(size), 0.f, 1.f };
        fContext->RSSetViewports(1, &viewport);
        BindShaders();
        fContext->OMSetDepthStencilState(fDepthStates[3].Get(), 0);
        ID3D11SamplerState* sampler = fSamplers[3].Get();
        fContext->PSSetSamplers(0, 1, &sampler);
        const UINT stride = sizeof(SceneVertex);
        const UINT offset = 0;
        ID3D11Buffer* quad = fClothingQuad.Get();
        fContext->IASetVertexBuffers(0, 1, &quad, &stride, &offset);

        bool complete = true;
        for (const auto& draw : draws) {
            auto* texture = GetBitmapTexture(draw.fTexture);
            if (!texture) {
                if (complete)
                    hsStatusMessageF("D3D11 clothing: could not upload a layer ({} bpp, compression {}).",
                                     draw.fTexture->GetPixelSize(), draw.fTexture->fCompressionType);
                complete = false;
                continue;
            }
            DrawConstants constants{};
            const auto& rect = draw.fRect;
            constants.fLocalToClip[0][0] = rect[2] * 0.5f;
            constants.fLocalToClip[0][3] = rect[0] + rect[2] * 0.5f;
            constants.fLocalToClip[1][1] = rect[3] * 0.5f;
            constants.fLocalToClip[1][3] = rect[1] + rect[3] * 0.5f;
            constants.fLocalToClip[2][2] = 1.f;
            constants.fLocalToClip[3][3] = 1.f;
            auto& stage = constants.fStages[0];
            std::memcpy(stage.fUVTransform, hsMatrix44::IdentityMatrix().fMap, sizeof(stage.fUVTransform));
            stage.fState[2] = 1;
            constants.fMaterialColor[0] = draw.fTint.r;
            constants.fMaterialColor[1] = draw.fTint.g;
            constants.fMaterialColor[2] = draw.fTint.b;
            constants.fMaterialColor[3] = draw.fTint.a;
            constants.fParameters[0] = 1.f;
            constants.fParameters[2] = -1.f;
            fContext->UpdateSubresource(fConstants.Get(), 0, nullptr, &constants, 0, 0);
            fContext->OMSetBlendState(draw.fBlend ? fClothingBlend.Get() : nullptr, nullptr, 0xffffffff);
            fContext->PSSetShaderResources(0, 1, &texture);
            fContext->Draw(6, 0);
        }
        ID3D11ShaderResourceView* nullTexture = nullptr;
        fContext->PSSetShaderResources(0, 1, &nullTexture);
        fContext->OMSetRenderTargets(0, nullptr, nullptr);
        fClothingMaterial = outfit->fMaterial;
        fClothingDraws = std::move(draws);
        fClothingComplete = complete;
        return complete;
    }

    ID3D11BlendState* GetMaterialBlend(uint32_t flags)
    {
        flags &= hsGMatState::kBlendMask | hsGMatState::kBlendNoColor | hsGMatState::kBlendInvertFinalColor |
                 hsGMatState::kBlendInvertFinalAlpha | hsGMatState::kBlendAlphaPremultiplied |
                 hsGMatState::kBlendSubtract | hsGMatState::kBlendRevSubtract;
        if (!flags)
            return nullptr;
        auto [entry, inserted] = fMaterialBlends.try_emplace(flags);
        if (!inserted)
            return entry->second.Get();

        D3D11_BLEND_DESC blend{};
        auto& target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_ONE;
        target.DestBlend = D3D11_BLEND_ZERO;
        target.BlendOp = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ONE;
        target.DestBlendAlpha = D3D11_BLEND_ZERO;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = (flags & hsGMatState::kBlendNoColor) ? 0 : D3D11_COLOR_WRITE_ENABLE_ALL;
        const bool invertAlpha = (flags & hsGMatState::kBlendInvertFinalAlpha) != 0;
        const auto alpha = invertAlpha ? D3D11_BLEND_INV_SRC_ALPHA : D3D11_BLEND_SRC_ALPHA;
        switch (flags & hsGMatState::kBlendMask) {
        case hsGMatState::kBlendAlpha:
        case hsGMatState::kBlendDetail:
            target.SrcBlend = (flags & hsGMatState::kBlendAlphaPremultiplied) ? D3D11_BLEND_ONE : alpha;
            target.DestBlend = invertAlpha ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_INV_SRC_ALPHA;
            target.DestBlendAlpha = target.DestBlend;
            break;
        case hsGMatState::kBlendMult:
            target.SrcBlend = D3D11_BLEND_ZERO;
            target.DestBlend = (flags & hsGMatState::kBlendInvertFinalColor) ? D3D11_BLEND_INV_SRC_COLOR : D3D11_BLEND_SRC_COLOR;
            break;
        case hsGMatState::kBlendAdd:
            target.DestBlend = D3D11_BLEND_ONE;
            break;
        case hsGMatState::kBlendAddColorTimesAlpha:
            target.SrcBlend = alpha;
            target.DestBlend = D3D11_BLEND_ONE;
            break;
        case hsGMatState::kBlendMADD:
            target.SrcBlend = D3D11_BLEND_DEST_COLOR;
            target.DestBlend = D3D11_BLEND_ONE;
            break;
        }
        if (flags & hsGMatState::kBlendSubtract)
            target.BlendOp = D3D11_BLEND_OP_SUBTRACT;
        else if (flags & hsGMatState::kBlendRevSubtract)
            target.BlendOp = D3D11_BLEND_OP_REV_SUBTRACT;
        CheckResult(fDevice->CreateBlendState(&blend, &entry->second), "CreateBlendState(material)");
        return entry->second.Get();
    }

    static bool UsesExplicitUVs(const plLayerInterface& layer)
    {
        constexpr uint32_t unsupported = hsGMatState::kMiscProjection | hsGMatState::kMiscBumpLayer |
                                         hsGMatState::kMiscBumpChans | hsGMatState::kMiscUseReflectionXform |
                                         hsGMatState::kMiscUseRefractionXform | hsGMatState::kMiscCam2Screen;
        return layer.GetUVWSrc() < kUVChannels && !(layer.GetMiscFlags() & unsupported);
    }

    static bool UsesCameraUVs(const plLayerInterface& layer)
    {
        constexpr uint32_t unsupported = hsGMatState::kMiscProjection | hsGMatState::kMiscCam2Screen |
                                         hsGMatState::kMiscBumpChans | hsGMatState::kMiscBumpLayer;
        const auto source = layer.GetUVWSrc();
        return !(layer.GetMiscFlags() & unsupported) &&
               (source == plLayerInterface::kUVWNormal || source == plLayerInterface::kUVWPosition ||
                source == plLayerInterface::kUVWReflect);
    }

    static hsMatrix44 TextureTransform(const plLayerInterface& layer, const plViewTransform& view)
    {
        const uint32_t flags = layer.GetMiscFlags();
        if (!(flags & (hsGMatState::kMiscUseReflectionXform | hsGMatState::kMiscUseRefractionXform)))
            return layer.GetTransform();

        auto cameraToEnvironment = view.GetCameraToWorld();
        const hsPoint3 origin(0.f, 0.f, 0.f);
        cameraToEnvironment.SetTranslate(&origin);
        for (size_t col = 0; col < 3; ++col)
            std::swap(cameraToEnvironment.fMap[1][col], cameraToEnvironment.fMap[2][col]);
        if (!(flags & hsGMatState::kMiscUseReflectionXform)) {
            for (size_t row = 0; row < 3; ++row)
                cameraToEnvironment.fMap[row][2] = -cameraToEnvironment.fMap[row][2];
        }
        return cameraToEnvironment;
    }

    static bool CombinesWithPrevious(const plLayerInterface& layer, const plLayerInterface& previous)
    {
        if (layer.GetMiscFlags() & hsGMatState::kMiscRestartPassHere)
            return false;
        if (previous.GetMiscFlags() & hsGMatState::kMiscBindNext)
            return true;
        return layer.GetTexture() && (layer.GetZFlags() & hsGMatState::kZNoZWrite) &&
               !(layer.GetMiscFlags() & hsGMatState::kMiscTroubledLoner) &&
               !(layer.GetBlendFlags() & (hsGMatState::kBlendNoColor | hsGMatState::kBlendAddColorTimesAlpha)) &&
               (!(layer.GetBlendFlags() & hsGMatState::kBlendAlpha) || layer.GetAmbientColor().a >= 1.f);
    }

    static bool SupportsProjector(const plLayerInterface* projection)
    {
        return projection && (projection->GetMiscFlags() & hsGMatState::kMiscProjection) &&
               projection->GetUVWSrc() == plLayerInterface::kUVWPosition;
    }

    static void SetAuthoredShading(DrawConstants& constants, const plIcicle& span,
                                   const plLayerInterface& layer, bool equippedHand)
    {
        if (equippedHand) {
            constants.fMaterialColor[0] = constants.fMaterialColor[1] = constants.fMaterialColor[2] = 1.f;
            constants.fMaterialColor[3] = 1.f;
            constants.fDisplayMode[1] = 1.f;
            return;
        }

        const uint32_t method = span.fProps & plSpan::kLiteMask;
        auto preshade = layer.GetPreshadeColor();
        auto ambient = layer.GetAmbientColor();
        bool useVertexColor = true;
        if (method == plSpan::kLiteVtxPreshaded) {
            const float emissiveVertex = (layer.GetShadeFlags() & hsGMatState::kShadeEmissive) ? 1.f : 0.f;
            preshade.Set(emissiveVertex, emissiveVertex, emissiveVertex, 1.f);
            ambient.Set(0.f, 0.f, 0.f, 1.f);
        } else if (method == plSpan::kLiteMaterial) {
            if (layer.GetShadeFlags() & hsGMatState::kShadeWhite)
                preshade.Set(1.f, 1.f, 1.f, 1.f);
            if (layer.GetShadeFlags() & hsGMatState::kShadeNoShade) {
                preshade.r *= preshade.r;
                preshade.g *= preshade.g;
                preshade.b *= preshade.b;
                useVertexColor = false;
            }
            constants.fDisplayMode[1] = 1.f;
        }

        constants.fPreshade[0] = preshade.r;
        constants.fPreshade[1] = preshade.g;
        constants.fPreshade[2] = preshade.b;
        constants.fMaterialColor[0] = ambient.r;
        constants.fMaterialColor[1] = ambient.g;
        constants.fMaterialColor[2] = ambient.b;
        // Particle emitters already bake their opacity curve into each vertex.
        constants.fMaterialColor[3] = (span.fTypeMask & plSpan::kParticleSpan) ? 1.f : layer.GetOpacity();
        constants.fParameters[1] = useVertexColor ? 1.f : 0.f;
    }

    static bool PackLight(SceneLight& target, const plLightInfo& source, float scale)
    {
        hsVector3 direction(0.f, 0.f, 0.f);
        if (const auto* omni = plOmniLightInfo::ConvertNoRef(&source)) {
            const hsPoint3 position = omni->GetWorldPosition();
            const float range = omni->GetRadius();
            target.fPosition[0] = position.fX;
            target.fPosition[1] = position.fY;
            target.fPosition[2] = position.fZ;
            target.fPosition[3] = range > 0.f ? range : 32767.f;
            target.fAttenuation[0] = omni->GetConstantAttenuation();
            target.fAttenuation[1] = omni->GetLinearAttenuation();
            target.fAttenuation[2] = omni->GetQuadraticAttenuation();
            target.fDiffuse[3] = 1.f;

            if (const auto* spot = plSpotLightInfo::ConvertNoRef(&source); spot && !spot->GetProjection()) {
                direction = -spot->GetWorldDirection();
                target.fDirection[3] = std::cos(spot->GetSpotOuter());
                target.fAmbient[3] = std::cos(spot->GetSpotInner());
                target.fAttenuation[3] = (std::max)(0.f, spot->GetFalloff());
                target.fDiffuse[3] = 2.f;
            }
        } else if (const auto* directional = plDirectionalLightInfo::ConvertNoRef(&source)) {
            direction = -directional->GetWorldDirection();
        } else {
            return false;
        }

        if (direction.MagnitudeSquared() > 0.f)
            direction.Normalize();
        target.fDirection[0] = direction.fX;
        target.fDirection[1] = direction.fY;
        target.fDirection[2] = direction.fZ;
        const auto& diffuse = source.GetDiffuse();
        const auto& ambient = source.GetAmbient();
        const auto& specular = source.GetSpecular();
        target.fDiffuse[0] = diffuse.r * scale;
        target.fDiffuse[1] = diffuse.g * scale;
        target.fDiffuse[2] = diffuse.b * scale;
        target.fAmbient[0] = ambient.r * scale;
        target.fAmbient[1] = ambient.g * scale;
        target.fAmbient[2] = ambient.b * scale;
        target.fSpecular[0] = specular.r * scale;
        target.fSpecular[1] = specular.g * scale;
        target.fSpecular[2] = specular.b * scale;
        return true;
    }

    static void SetSurfaceTransforms(DrawConstants& constants, const plIcicle& span, const Geometry& geometry,
                                     const plViewTransform& view)
    {
        const auto& localToWorld = geometry.fWorldSpace ? hsMatrix44::IdentityMatrix() : span.fLocalToWorld;
        const auto& worldToLocal = geometry.fWorldSpace ? hsMatrix44::IdentityMatrix() : span.fWorldToLocal;
        hsMatrix44 normalToWorld;
        worldToLocal.GetTranspose(&normalToWorld);
        std::memcpy(constants.fLocalToWorld, localToWorld.fMap, sizeof(constants.fLocalToWorld));
        std::memcpy(constants.fNormalToWorld, normalToWorld.fMap, sizeof(constants.fNormalToWorld));
        std::memcpy(constants.fWorldToCamera, view.GetWorldToCamera().fMap, sizeof(constants.fWorldToCamera));
        const auto eyePosition = view.GetPosition();
        constants.fCameraPosition[0] = eyePosition.fX;
        constants.fCameraPosition[1] = eyePosition.fY;
        constants.fCameraPosition[2] = eyePosition.fZ;
    }

    static void SetSceneLighting(DrawConstants& constants, const plIcicle& span, const plLayerInterface& layer)
    {
        const size_t available = span.GetNumLights(false);
        size_t count = 0;
        for (size_t i = 0; i < available && count < kSceneLights; ++i) {
            const auto* light = span.GetLight(i, false);
            const float scale = span.GetLightScale(i, false);
            if (scale > 0.f && PackLight(constants.fLights[count], *light, scale))
                ++count;
        }
        if (!count)
            return;

        constants.fCameraPosition[3] = static_cast<float>(count);

        const uint32_t method = span.fProps & plSpan::kLiteMask;
        const auto& diffuse = layer.GetRuntimeColor();
        constants.fDiffuseMaterial[0] = diffuse.r;
        constants.fDiffuseMaterial[1] = diffuse.g;
        constants.fDiffuseMaterial[2] = diffuse.b;
        constants.fDiffuseMaterial[3] = method == plSpan::kLiteMaterial ? 0.f : 1.f;
        if (method != plSpan::kLiteVtxPreshaded) {
            if (method == plSpan::kLiteMaterial && (layer.GetShadeFlags() & hsGMatState::kShadeNoShade)) {
                const auto& color = layer.GetPreshadeColor();
                const bool white = (layer.GetShadeFlags() & hsGMatState::kShadeWhite) != 0;
                constants.fAmbientMaterial[0] = white ? 1.f : color.r;
                constants.fAmbientMaterial[1] = white ? 1.f : color.g;
                constants.fAmbientMaterial[2] = white ? 1.f : color.b;
            } else {
                constants.fAmbientMaterial[3] = 1.f;
            }
            if (layer.GetShadeFlags() & hsGMatState::kShadeSpecular) {
                const auto& specular = layer.GetSpecularColor();
                constants.fSpecularMaterial[0] = specular.r;
                constants.fSpecularMaterial[1] = specular.g;
                constants.fSpecularMaterial[2] = specular.b;
                constants.fSpecularMaterial[3] = (std::max)(0.001f, layer.GetSpecularPower());
            }
        }
    }

    static void SetFog(DrawConstants& constants, const plFogEnvironment& fog, const plLayerInterface& layer,
                       bool vertexFog = false)
    {
        if (fog.GetType() >= plFogEnvironment::kNoFog || (layer.GetShadeFlags() & hsGMatState::kShadeReallyNoFog))
            return;

        hsColorRGBA color;
        if (vertexFog || fog.GetType() == plFogEnvironment::kLinearFog) {
            float start, end;
            fog.GetPipelineParams(&start, &end, &color);
            if (!std::isfinite(start) || !std::isfinite(end) || start == end)
                return;
            constants.fFogParameters[0] = start;
            constants.fFogParameters[1] = end;
        } else {
            float density;
            fog.GetPipelineParams(&density, &color);
            if (!std::isfinite(density) || density <= 0.f)
                return;
            constants.fFogParameters[2] = density;
        }
        const auto blend = layer.GetBlendFlags();
        switch (blend & hsGMatState::kBlendMask) {
        case hsGMatState::kBlendAdd:
        case hsGMatState::kBlendMADD:
        case hsGMatState::kBlendAddColorTimesAlpha:
            color.Set(0.f, 0.f, 0.f, 1.f);
            break;
        case hsGMatState::kBlendMult: {
            const float neutral = (blend & hsGMatState::kBlendInvertFinalColor) ? 0.f : 1.f;
            color.Set(neutral, neutral, neutral, 1.f);
            break;
        }
        }
        constants.fFogColor[0] = color.r;
        constants.fFogColor[1] = color.g;
        constants.fFogColor[2] = color.b;
        constants.fFogColor[3] = static_cast<float>(fog.GetType() + 1);
    }

    void SetMaterialState(const plLayerInterface& layer, const plIcicle& span, const Geometry& geometry,
                                   const plViewTransform& view, bool equippedHand, bool projectedLight = false)
    {
        const uint32_t zFlags = layer.GetZFlags();
        const unsigned zState = ((projectedLight || (zFlags & hsGMatState::kZNoZWrite)) ? 1 : 0) |
                                ((zFlags & hsGMatState::kZNoZRead) ? 2 : 0);
        size_t cull = 0;
        if (!equippedHand && !fDisplayProjection && !fDrawingTransferTexture &&
            !(layer.GetMiscFlags() & hsGMatState::kMiscTwoSided)) {
            const bool localParity = !geometry.fWorldSpace && span.fLocalToWorld.GetParity();
            const bool leftHanded = view.GetOrthogonal() ^ localParity ^ view.GetWorldToCamera().GetParity();
            cull = leftHanded ? 2 : 1;
        }
        fContext->RSSetState(fRasterizers[(zFlags & hsGMatState::kZIncLayer) != 0][cull].Get());
        fContext->OMSetDepthStencilState(fDepthStates[zState].Get(), 0);
        uint32_t blend = layer.GetBlendFlags();
        if (projectedLight)
            blend = (blend & hsGMatState::kBlendMask) == hsGMatState::kBlendAlpha
                ? hsGMatState::kBlendAddColorTimesAlpha : hsGMatState::kBlendAdd;
        fContext->OMSetBlendState(GetMaterialBlend(blend), nullptr, 0xffffffff);
    }

    static plShaderID::ID ShaderID(const plShader* shader)
    {
        return shader && shader->GetDecl() ? shader->GetDecl()->GetID() : plShaderID::Unregistered;
    }

    template <typename Shader>
    Shader* GetWaveShader(plShaderID::ID id, std::unordered_map<plShaderID::ID, ComPtr<Shader>>& cache)
    {
        const auto* entry = std::find_if(std::begin(kWaveShaderEntries), std::end(kWaveShaderEntries),
                                        [id](const auto& shader) { return shader.fID == id; });
        if (entry == std::end(kWaveShaderEntries))
            return nullptr;
        auto [item, inserted] = cache.try_emplace(id);
        if (inserted) {
            constexpr bool vertex = std::is_same_v<Shader, ID3D11VertexShader>;
            auto blob = CompileShader(entry->fEntry, vertex ? "vs_4_0" : "ps_4_0",
                                      kWaveShader, sizeof(kWaveShader) - 1);
            if (blob) {
                if constexpr (vertex)
                    CheckResult(fDevice->CreateVertexShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                                            nullptr, &item->second), entry->fEntry);
                else
                    CheckResult(fDevice->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                                           nullptr, &item->second), entry->fEntry);
            }
        }
        return item->second.Get();
    }

    static void CopyWaveRegisters(WaveConstants& constants, const plShader& shader)
    {
        const size_t count = std::min<size_t>(shader.GetNumConsts(), constants.fRegisters.size());
        if (count)
            std::memcpy(constants.fRegisters.data(), shader.GetConstBasePtr(), count * sizeof(plShaderConst));
    }

    static void SetWaveVertexConstants(WaveConstants& constants, const plShader& shader,
                                       const std::array<plLayerInterface*, kTextureStages>& layers,
                                       const hsMatrix44& localToWorld, const plViewTransform& view,
                                       const DrawConstants& fog)
    {
        CopyWaveRegisters(constants, shader);
        auto& registers = constants.fRegisters;
        const auto eye = view.GetCameraToWorld().GetTranslate();
        for (size_t i = 0; i < shader.GetNumPipeConsts(); ++i) {
            const auto& pipe = shader.GetPipeConst(i);
            const auto type = pipe.fType;
            const size_t reg = pipe.fReg;
            if (reg >= registers.size())
                continue;
            switch (type) {
            case plPipeConst::kWorldToNDC:
                if (reg + 4 <= registers.size())
                    std::memcpy(registers[reg].data(), view.GetWorldToNDC().fMap, 4 * sizeof(registers[reg]));
                break;
            case plPipeConst::kLocalToWorld:
                if (reg + 3 <= registers.size())
                    std::memcpy(registers[reg].data(), localToWorld.fMap, 3 * sizeof(registers[reg]));
                break;
            case plPipeConst::kCamPosWorld:
                registers[reg] = { eye.fX, eye.fY, eye.fZ, 1.f };
                break;
            case plPipeConst::kLayRuntime: {
                const auto& color = layers[0]->GetRuntimeColor();
                registers[reg] = { color.r, color.g, color.b, layers[0]->GetOpacity() };
                break;
            }
            case plPipeConst::kFogSet: {
                const float start = fog.fFogParameters[0];
                const float end = fog.fFogParameters[1];
                registers[reg] = end > start ? std::array{ -end, 1.f / (start - end), 0.f, 1.f }
                                             : std::array{ 1.f, 0.f, 0.f, 1.f };
                break;
            }
            default:
                if (type >= plPipeConst::kTex3x4_0 && type <= plPipeConst::kTex1x4_7) {
                    const auto texture = type - plPipeConst::kTex3x4_0;
                    const auto stage = texture % 8;
                    const size_t rows = 3 - texture / 8;
                    if (stage < layers.size() && layers[stage] && reg + rows <= registers.size())
                        std::memcpy(registers[reg].data(), layers[stage]->GetTransform().fMap,
                                    rows * sizeof(registers[reg]));
                }
                break;
            }
        }

        // The D3D9 draw updates its own camera-relative constants. The native
        // shader needs the same sphere relative to the current eye or cube face.
        const auto id = ShaderID(&shader);
        if (id == plShaderID::vs_WaveFixedFin7 || id == plShaderID::vs_WaveDecEnv_7) {
            const bool water = id == plShaderID::vs_WaveFixedFin7;
            const size_t sphereReg = water ? size_t(plFixedVS7::kEnvSphereWorld) : size_t(plWaveDecVS::kEnvSphereWorld);
            const size_t adjustReg = water ? size_t(plFixedVS7::kEnvAdjust) : size_t(plWaveDecVS::kEnvAdjust);
            if (sphereReg < shader.GetNumConsts()) {
                const auto& sphere = registers[sphereReg];
                const hsVector3 toCenter(sphere[0] - eye.fX, sphere[1] - eye.fY, sphere[2] - eye.fZ);
                registers[adjustReg] = { toCenter.fX, toCenter.fY, toCenter.fZ, toCenter.MagnitudeSquared() - sphere[3] };
            }
        }
    }

    bool DrawWavePass(const hsGMaterial& material, const plIcicle& span, const Geometry& geometry, const plViewTransform& view,
                      const plFogEnvironment& defaultFog,
                      const std::array<plLayerInterface*, kTextureStages>& layers)
    {
        const auto& base = *layers[0];
        auto* vertex = base.GetVertexShader();
        auto* pixel = base.GetPixelShader();
        auto* vertexProgram = GetWaveShader(ShaderID(vertex), fWaveVertexShaders);
        if (!vertexProgram)
            return false;
        const auto pixelID = ShaderID(pixel);
        auto* pixelProgram = GetWaveShader(pixelID, fWavePixelShaders);
        if (!pixelProgram)
            return false;

        WaveConstants vertexConstants, pixelConstants;
        DrawConstants fog{};
        SetFog(fog, span.fFogEnvironment ? *span.fFogEnvironment : defaultFog, base, true);
        const auto& localToWorld = geometry.fWorldSpace ? hsMatrix44::IdentityMatrix() : span.fLocalToWorld;
        SetWaveVertexConstants(vertexConstants, *vertex, layers, localToWorld, view, fog);
        CopyWaveRegisters(pixelConstants, *pixel);
        if (fog.fFogParameters[1] > fog.fFogParameters[0])
            std::memcpy(pixelConstants.fFogColor, fog.fFogColor, sizeof(fog.fFogColor));
        const uint32_t blend = base.GetBlendFlags();
        if ((blend & (hsGMatState::kBlendTest | hsGMatState::kBlendAlpha | hsGMatState::kBlendAddColorTimesAlpha)) &&
            !(blend & hsGMatState::kBlendAlphaAlways))
            pixelConstants.fAlphaTest[0] = (blend & hsGMatState::kBlendAlphaTestHigh) ? 64.f / 255.f : 1.f / 255.f;

        std::array<ID3D11ShaderResourceView*, kTextureSlots> textures{};
        std::array<ID3D11SamplerState*, kTextureStages> samplers{};
        for (size_t i = 0; i < layers.size() && layers[i]; ++i) {
            const auto& layer = *layers[i];
            auto* bitmap = layer.GetTexture();
            const bool cube = plCubicEnvironmap::ConvertNoRef(bitmap) || plCubicRenderTarget::ConvertNoRef(bitmap);
            const bool normalData = pixelID == plShaderID::ps_MoreCosines || pixelID == plShaderID::ps_BiasNormals ||
                                    (i == 0 && pixelID == plShaderID::ps_WaveDecEnv);
            textures[cube ? kTextureStages + i : i] = GetBitmapTexture(bitmap, normalData);
            samplers[i] = fSamplers[layer.GetClampFlags() & hsGMatState::kClampTexture].Get();
        }

        fContext->UpdateSubresource(fWaveVertexConstants.Get(), 0, nullptr, &vertexConstants, 0, 0);
        fContext->UpdateSubresource(fWavePixelConstants.Get(), 0, nullptr, &pixelConstants, 0, 0);
        ID3D11Buffer* vsConstants = fWaveVertexConstants.Get();
        ID3D11Buffer* psConstants = fWavePixelConstants.Get();
        fContext->VSSetConstantBuffers(1, 1, &vsConstants);
        fContext->PSSetConstantBuffers(1, 1, &psConstants);
        fContext->VSSetShader(vertexProgram, nullptr, 0);
        fContext->PSSetShader(pixelProgram, nullptr, 0);
        SetMaterialState(base, span, geometry, view, false);
        fContext->PSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
        fContext->PSSetShaderResources(0, static_cast<UINT>(textures.size()), textures.data());
        fContext->DrawIndexed(geometry.fIndexCount, 0, 0);
        fContext->VSSetShader(fVertexShader.Get(), nullptr, 0);
        fContext->PSSetShader(fPixelShader.Get(), nullptr, 0);
        if (!fActiveRenderTexture && ShaderID(vertex) == plShaderID::vs_WaveFixedFin7 &&
            fLoggedWaves.insert(material.GetKeyName()).second) {
            const auto* environment = layers[3] ? layers[3]->GetTexture() : nullptr;
            hsStatusMessageF("D3D11 scene: WaveSet7 {} drew with normals {} and environment {} (bound {}).",
                             material.GetKeyName(), textures[0] != nullptr,
                             environment ? environment->GetKeyName() : ST::string(), textures[7] != nullptr);
        }
        ++fDrawCalls;
        return true;
    }

    void DrawMaterialPass(const plIcicle& span, hsGMaterial& material, const Geometry& geometry,
                          const hsMatrix44& localToClip, const std::array<plLayerInterface*, kTextureStages>& layers,
                          size_t count, const plViewTransform& view, const plFogEnvironment& defaultFog,
                          bool equippedHand, bool useLights, const plLightInfo* projector = nullptr, float lightScale = 1.f)
    {
        const auto* layer = layers[0];
        const uint32_t blend = layer->GetBlendFlags();
        const bool overallProjection = projector && projector->OverAll();
        DrawConstants constants{};
        std::array<ID3D11ShaderResourceView*, kTextureSlots> textures{};
        std::array<ID3D11SamplerState*, kTextureStages> samplers{};
        bool hasUpperTexture = false;
        const plLayerInterface* lightmap = nullptr;
        const plLayerInterface* reflection = nullptr;
        ID3D11SamplerState* projectionSampler = nullptr;
        if (projector) {
            const auto& projection = *projector->GetProjection();
            textures[kProjectionTextureSlot] = GetBitmapTexture(projection.GetTexture());
            if (!textures[kProjectionTextureSlot] || !PackLight(constants.fLights[0], *projector, lightScale))
                return;
            projectionSampler = fSamplers[projection.GetClampFlags() & hsGMatState::kClampTexture].Get();
            std::memcpy(constants.fWorldToProjector, projection.GetTransform().fMap,
                        sizeof(constants.fWorldToProjector));
            constants.fProjectionParameters[0] = 1.f;
            constants.fProjectionParameters[1] = (projection.GetMiscFlags() & hsGMatState::kMiscPerspProjection) != 0;
        }
        for (size_t i = 0; i < count && !overallProjection; ++i) {
            const auto& current = *layers[i];
            auto& stage = constants.fStages[i];
            const bool explicitUVs = UsesExplicitUVs(current);
            const bool cameraUVs = UsesCameraUVs(current);
            auto* bitmap = current.GetTexture();
            const bool outfit = i == 0 && (equippedHand || &material == fClothingMaterial);
            const bool cube = !outfit && (plCubicEnvironmap::ConvertNoRef(bitmap) || plCubicRenderTarget::ConvertNoRef(bitmap));
            auto*& texture = textures[cube ? kTextureStages + i : i];
            if (outfit)
                texture = fClothingAtlas.Get();
            else if (cameraUVs || (explicitUVs && (i == 0 || current.GetUVWSrc() < geometry.fUVCount)))
                texture = GetBitmapTexture(bitmap);
            if (texture) {
                const auto transform = TextureTransform(current, view);
                std::memcpy(stage.fUVTransform, transform.fMap, sizeof(stage.fUVTransform));
                stage.fState[1] = cameraUVs || (explicitUVs && current.GetUVWSrc() < geometry.fUVCount)
                    ? current.GetUVWSrc() : 0;
                stage.fState[2] = 1;
                stage.fState[3] = cube ? 1 : 0;
                if (cube)
                    reflection = &current;
                if (i > 0) {
                    hasUpperTexture = true;
                    if (current.GetMiscFlags() & hsGMatState::kMiscLightMap)
                        lightmap = &current;
                }
            }
            stage.fState[0] = equippedHand ? blend & ~hsGMatState::kBlendNoTexColor : current.GetBlendFlags();
            samplers[i] = fSamplers[current.GetClampFlags() & hsGMatState::kClampTexture].Get();
        }
        // An unsupported upper texture must not overwrite a working base pass.
        if (!overallProjection && !constants.fStages[0].fState[2] && layer != material.GetLayer(0) && layer->GetTexture() &&
            !(blend & hsGMatState::kBlendNoColor))
            return;

        std::memcpy(constants.fLocalToClip, localToClip.fMap, sizeof(constants.fLocalToClip));
        if (fDisplayProjection) {
            std::memcpy(constants.fDisplayProjection, fDisplayProjection->fMap, sizeof(constants.fDisplayProjection));
            constants.fDisplayMode[0] = 1.f;
        }
        SetAuthoredShading(constants, span, *layer, equippedHand);
        if (!equippedHand) {
            SetSurfaceTransforms(constants, span, geometry, view);
            if (projector) {
                constants.fCameraPosition[3] = 1.f;
                const auto& diffuse = layer->GetRuntimeColor();
                constants.fDiffuseMaterial[0] = diffuse.r;
                constants.fDiffuseMaterial[1] = diffuse.g;
                constants.fDiffuseMaterial[2] = diffuse.b;
                constants.fDiffuseMaterial[3] = (span.fProps & plSpan::kLiteMask) == plSpan::kLiteMaterial ? 0.f : 1.f;
                if (overallProjection) {
                    std::fill_n(constants.fDiffuseMaterial, 3, 1.f);
                    constants.fDiffuseMaterial[3] = 0.f;
                    constants.fMaterialColor[3] = 1.f;
                    constants.fDisplayMode[1] = 1.f;
                }
                std::fill_n(constants.fPreshade, 3, 0.f);
                std::fill_n(constants.fMaterialColor, 3, 0.f);
            } else if (useLights) {
                SetSceneLighting(constants, span, *layer);
            }
            SetFog(constants, span.fFogEnvironment ? *span.fFogEnvironment : defaultFog, *layer);
            if (projector)
                std::fill_n(constants.fFogColor, 3, 0.f);
        }
        constants.fParameters[0] = static_cast<float>(count);
        const bool alphaTest = !overallProjection && (blend & (hsGMatState::kBlendTest | hsGMatState::kBlendAlpha |
                                         hsGMatState::kBlendAddColorTimesAlpha)) && !(blend & hsGMatState::kBlendAlphaAlways);
        constants.fParameters[2] = alphaTest ? ((blend & hsGMatState::kBlendAlphaTestHigh) ? 64.f / 255.f : 1.f / 255.f) : -1.f;
        fContext->UpdateSubresource(fConstants.Get(), 0, nullptr, &constants, 0, 0);

        SetMaterialState(*layer, span, geometry, view, equippedHand, projector != nullptr);
        if (overallProjection)
            fContext->OMSetBlendState(GetMaterialBlend(projector->GetProjection()->GetBlendFlags()), nullptr, 0xffffffff);
        fContext->PSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
        if (projector)
            fContext->PSSetSamplers(kTextureStages, 1, &projectionSampler);
        fContext->PSSetShaderResources(0, static_cast<UINT>(textures.size()), textures.data());
        fContext->DrawIndexed(geometry.fIndexCount, 0, 0);
        if (projector) {
            if (!fLoggedProjection) {
                hsStatusMessageF("D3D11 scene: applied projected light {} to {}.",
                                 projector->GetKeyName(), material.GetKeyName());
                fLoggedProjection = true;
            }
            ++fDrawCalls;
            return;
        }
        if (reflection && !fLoggedCubemap) {
            hsStatusMessageF("D3D11 scene: drew cubemap layer {} on {}.",
                             reflection->GetKeyName(), material.GetKeyName());
            fLoggedCubemap = true;
        }
        if (!fLoggedFog && constants.fFogColor[3] > 0.f) {
            hsStatusMessageF("D3D11 scene: applied scene fog to {}.", material.GetKeyName());
            fLoggedFog = true;
        }
        if (!fLoggedLighting && constants.fCameraPosition[3] > 0.f) {
            hsStatusMessageF("D3D11 scene: rendered {} with {} real-time lights.",
                             material.GetKeyName(), static_cast<unsigned>(constants.fCameraPosition[3]));
            fLoggedLighting = true;
        }
        if (hasUpperTexture && !fLoggedLayering) {
            hsStatusMessage("D3D11 scene: combined multiple material textures in one pass.");
            fLoggedLayering = true;
        }
        if (lightmap && !fLoggedLightmap) {
            hsStatusMessageF("D3D11 scene: drew baked lightmap {} on UV channel {}.",
                             lightmap->GetKeyName(), lightmap->GetUVWSrc());
            fLoggedLightmap = true;
        }
        if (geometry.fWorldSpace && !fLoggedSkinning) {
            hsStatusMessage("D3D11 scene: rendered an animated skinned mesh.");
            fLoggedSkinning = true;
        }
        ++fDrawCalls;
    }

    void DrawSpan(plDrawableSpans* drawable, const plIcicle& span, uint32_t index,
                  const hsMatrix44& worldToClip, const plViewTransform& view, const plFogEnvironment& defaultFog,
                  bool equippedHand, bool baseOnly, bool useLights, bool useProjectors = false)
    {
        auto* material = drawable->GetMaterial(span.fMaterialIdx);
        if (!material || !material->GetNumLayers())
            return;
        if (fEvaluatedMaterials.insert(material).second)
            material->Eval(fFrameTime, static_cast<uint32_t>(fFrame));
        const Geometry* geometry = GetGeometry(drawable, span, index);
        if (!geometry)
            return;
        if ((span.fTypeMask & plSpan::kParticleSpan) && !fActiveRenderTexture &&
            fLoggedParticles.insert(material->GetKeyName()).second) {
            hsStatusMessageF("D3D11 scene: uploaded {} camera-facing particles for {}.",
                             static_cast<const plParticleSpan&>(span).fNumParticles, material->GetKeyName());
        }
        const hsMatrix44 localToClip = geometry->fWorldSpace ? worldToClip : worldToClip * span.fLocalToWorld;
        const UINT stride = sizeof(SceneVertex);
        const UINT offset = 0;
        ID3D11Buffer* vertices = geometry->fVertices.Get();
        fContext->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
        fContext->IASetIndexBuffer(geometry->fIndices.Get(), DXGI_FORMAT_R16_UINT, 0);

        const bool singleLayer = baseOnly || equippedHand || material == fClothingMaterial;
        const size_t end = singleLayer ? 1 : material->GetNumLayers();
        plLayerInterface* lightmap = nullptr;
        if (!singleLayer) {
            for (size_t j = material->GetNumPiggyBacks(); j > 0; --j) {
                auto* piggyback = material->GetPiggyBack(j - 1);
                if (piggyback && (piggyback->GetMiscFlags() & hsGMatState::kMiscLightMap) &&
                    UsesExplicitUVs(*piggyback) && piggyback->GetTexture()) {
                    lightmap = piggyback;
                    break;
                }
            }
        }
        for (size_t i = 0; i < end;) {
            auto* base = material->GetLayer(i++);
            if (!base)
                continue;
            std::array<plLayerInterface*, kTextureStages> layers{ base };
            if (!singleLayer && base->GetVertexShader() && base->GetPixelShader()) {
                size_t count = 1;
                while (count < layers.size() && i + count - 1 < end) {
                    auto* next = material->GetLayer(i + count - 1);
                    if (!next || next->GetVertexShader() != base->GetVertexShader() ||
                        next->GetPixelShader() != base->GetPixelShader() ||
                        (next->GetMiscFlags() & hsGMatState::kMiscRestartPassHere))
                        break;
                    layers[count++] = next;
                }
                if (DrawWavePass(*material, span, *geometry, view, defaultFog, layers)) {
                    i += count - 1;
                    continue;
                }
                layers.fill(nullptr);
                layers[0] = base;
            }
            size_t count = 1;
            if (!(base->GetBlendFlags() & hsGMatState::kBlendNoColor) &&
                !(base->GetMiscFlags() & hsGMatState::kMiscTroubledLoner)) {
                const size_t textureLimit = lightmap ? layers.size() - 1 : layers.size();
                while (i < end && count < textureLimit) {
                    auto* next = material->GetLayer(i);
                    if (!next || !CombinesWithPrevious(*next, *layers[count - 1]))
                        break;
                    if (count + 1 == textureLimit && i + 1 < end &&
                        (next->GetMiscFlags() & hsGMatState::kMiscBindNext))
                        break;
                    layers[count++] = next;
                    ++i;
                }
                if (lightmap)
                    layers[count++] = lightmap;
            }
            DrawMaterialPass(span, *material, *geometry, localToClip, layers, count, view, defaultFog,
                             equippedHand, useLights);
            if (useProjectors && !singleLayer &&
                !(base->GetBlendFlags() & hsGMatState::kBlendNoColor) &&
                !(base->GetMiscFlags() & (hsGMatState::kMiscBumpLayer | hsGMatState::kMiscBumpChans))) {
                for (size_t j = 0; j < span.GetNumLights(true); ++j) {
                    const auto* light = span.GetLight(j, true);
                    const auto* projection = light->GetProjection();
                    const float scale = span.GetLightScale(j, true);
                    if (!light->OverAll() && scale > 0.f && SupportsProjector(projection)) {
                        DrawMaterialPass(span, *material, *geometry, localToClip, layers, count, view, defaultFog,
                                         false, false, light, scale);
                    }
                }
            }
        }
        if (useProjectors && !singleLayer && material->GetLayer(0)) {
            for (size_t j = 0; j < span.GetNumLights(true); ++j) {
                const auto* light = span.GetLight(j, true);
                const auto* projection = light->GetProjection();
                const float scale = span.GetLightScale(j, true);
                if (light->OverAll() && scale > 0.f && SupportsProjector(projection) &&
                    (projection->GetBlendFlags() & hsGMatState::kBlendMask) == hsGMatState::kBlendAdd) {
                    const std::array<plLayerInterface*, kTextureStages> layers{ material->GetLayer(0) };
                    DrawMaterialPass(span, *material, *geometry, localToClip, layers, 1, view, defaultFog,
                                     false, false, light, scale);
                }
            }
        }
    }

    bool CreatePuzzleTarget(ID3D11RenderTargetView* formatSource)
    {
        if (fPuzzleTarget)
            return true;
        D3D11_RENDER_TARGET_VIEW_DESC source{};
        formatSource->GetDesc(&source);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = fEyeWidth;
        desc.Height = fEyeHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = source.Format;
        desc.SampleDesc.Count = 1;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11RenderTargetView> target;
        if (!CheckResult(fDevice->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D(puzzle view)") ||
            !CheckResult(fDevice->CreateRenderTargetView(texture.Get(), nullptr, &target), "CreateRenderTargetView(puzzle view)") ||
            !CheckResult(fDevice->CreateShaderResourceView(texture.Get(), nullptr, &fPuzzleImage), "CreateShaderResourceView(puzzle view)"))
            return false;
        fPuzzleTarget = std::move(target);
        return true;
    }

    void DrawScreenOverlay(ID3D11Buffer* vertices, UINT vertexCount, const hsMatrix44& toClip,
                           const hsColorRGBA& color, ID3D11ShaderResourceView* texture = nullptr,
                           bool vignette = false, bool depthTest = false, UINT firstVertex = 0)
    {
        DrawConstants constants{};
        std::memcpy(constants.fLocalToClip, toClip.fMap, sizeof(constants.fLocalToClip));
        constants.fMaterialColor[0] = color.r;
        constants.fMaterialColor[1] = color.g;
        constants.fMaterialColor[2] = color.b;
        constants.fMaterialColor[3] = color.a;
        constants.fParameters[2] = -1.f;
        constants.fDisplayMode[2] = vignette ? 1.f : 0.f;
        if (texture) {
            constants.fParameters[0] = 1.f;
            constants.fStages[0].fState[0] = hsGMatState::kBlendNoTexAlpha;
            constants.fStages[0].fState[2] = 1;
            for (size_t i = 0; i < 4; ++i)
                constants.fStages[0].fUVTransform[i][i] = 1.f;
            auto* sampler = fSamplers[3].Get();
            fContext->PSSetSamplers(0, 1, &sampler);
        }
        fContext->UpdateSubresource(fConstants.Get(), 0, nullptr, &constants, 0, 0);
        fContext->RSSetState(fRasterizers[0][0].Get());
        fContext->OMSetDepthStencilState(fDepthStates[depthTest ? 1 : 3].Get(), 0);
        fContext->OMSetBlendState(color.a < 1.f ? GetMaterialBlend(hsGMatState::kBlendAlpha) : nullptr,
                                  nullptr, 0xffffffff);
        fContext->PSSetShaderResources(0, 1, &texture);
        const UINT stride = sizeof(SceneVertex);
        const UINT offset = 0;
        fContext->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
        fContext->Draw(vertexCount, firstVertex);
    }
};

plDX11Pipeline::plDX11Pipeline()
    : plNullPipeline(nullptr, nullptr, &kOffscreenMode), fImpl(std::make_unique<Impl>())
{
}

plDX11Pipeline::~plDX11Pipeline() = default;

bool plDX11Pipeline::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t width, uint32_t height,
                                bool legacyColor)
{
    return fImpl->Initialize(device, context, width, height, legacyColor);
}

void plDX11Pipeline::SetGraphicsQuality(int samples, int anisotropy)
{
    fImpl->SetGraphicsQuality(samples, anisotropy);
}

void plDX11Pipeline::StartFrame()
{
    fImpl->StartFrame();
}

bool plDX11Pipeline::SupportsRenderTexture(const plRenderRequest& request)
{
    const auto* target = request.GetRenderTarget();
    if (!target)
        return false;
    if (plDynamicEnvMap::ConvertNoRef(target->GetParent()))
        return true;
    const auto* drawable = plDrawableSpans::ConvertNoRef(request.GetClearDrawable());
    if (!drawable || drawable->GetSpanArray().empty())
        return false;
    auto* material = drawable->GetMaterial(drawable->GetSpan(0)->fMaterialIdx);
    const auto* layer = material && material->GetNumLayers() ? material->GetLayer(0) : nullptr;
    const auto id = layer ? Impl::ShaderID(layer->GetVertexShader()) : plShaderID::Unregistered;
    return id == plShaderID::vs_CompCosines || id == plShaderID::vs_WaveGraph2;
}

void plDX11Pipeline::DrawRenderTexture(const plRenderRequest& request, plPageTreeMgr& pages, const plPipeline& scene)
{
    auto* face = request.GetRenderTarget();
    auto* cube = face->GetParent();
    auto* bitmap = cube ? static_cast<plRenderTarget*>(cube) : face;
    UINT slice = 0;
    if (cube) {
        constexpr plCubicRenderTarget::Faces order[] = {
            plCubicRenderTarget::kRightFace, plCubicRenderTarget::kLeftFace,
            plCubicRenderTarget::kTopFace, plCubicRenderTarget::kBottomFace,
            plCubicRenderTarget::kFrontFace, plCubicRenderTarget::kBackFace
        };
        while (slice < std::size(order) && cube->GetFace(order[slice]) != face)
            ++slice;
        if (slice == std::size(order))
            return;
    }
    auto* texture = fImpl->GetRenderTexture(bitmap, true);
    if (!texture)
        return;

    auto view = request.GetViewTransform();
    view.SetScreenSize(face->GetWidth(), face->GetHeight());
    view.SetViewPort(0.f, 0.f, 1.f, 1.f);
    SetViewTransform(view);
    const uint32_t previousDrawableMask = GetDrawableTypeMask();
    const uint32_t previousSubDrawableMask = fView.GetSubDrawableTypeMask();
    const uint32_t previousRenderState = fView.fRenderState;
    fView.fRenderState = request.GetRenderState();
    plFogEnvironment fog;
    if (request.GetFogStart() >= 0.f) {
        const float end = request.GetYon();
        fog.Set(end * (1.f - request.GetFogStart()), end, 1.f, &request.GetClearColor());
    }
    fView.SetDefaultFog(fog);
    fLightSource = &scene;
    fImpl->fActiveRenderTexture = bitmap;
    const auto drawCount = fImpl->fDrawCalls;
    const std::array<ID3D11ShaderResourceView*, kTextureSlots> nullTextures{};
    auto* context = fImpl->fContext.Get();
    context->PSSetShaderResources(0, static_cast<UINT>(nullTextures.size()), nullTextures.data());
    auto* target = texture->fFaces[slice].Get();
    context->OMSetRenderTargets(1, &target, texture->fDepth.Get());
    const D3D11_VIEWPORT viewport{ 0.f, 0.f, static_cast<float>(face->GetWidth()),
                                  static_cast<float>(face->GetHeight()), 0.f, 1.f };
    context->RSSetViewports(1, &viewport);
    fImpl->BindShaders();
    if (texture->fDepth)
        context->ClearDepthStencilView(texture->fDepth.Get(), D3D11_CLEAR_DEPTH, request.GetClearDepth(), 0);
    if (auto* clearDrawable = request.GetClearDrawable()) {
        fImpl->fDrawingTransferTexture = true;
        SetDrawableTypeMask(plDrawable::kNormal);
        SetSubDrawableTypeMask(plDrawable::kSubAllTypes);
        Draw(clearDrawable);
        fImpl->fDrawingTransferTexture = false;
    } else {
        const auto& clear = request.GetClearColor();
        const float color[4] = { clear.r, clear.g, clear.b, clear.a };
        context->ClearRenderTargetView(target, color);
        SetDrawableTypeMask(request.GetDrawableMask());
        SetSubDrawableTypeMask(request.GetSubDrawableMask());
        if (!request.GetVisForce().Empty()) {
            auto* vis = plGlobalVisMgr::Instance();
            vis->DisableNormal();
            vis->ForceVisSets(request.GetVisForce(), false);
        }
        (request.GetPageTreeMgr() ? *request.GetPageTreeMgr() : pages).Render(this);
    }
    context->OMSetRenderTargets(0, nullptr, nullptr);
    if (fImpl->fLoggedRenderTextures.insert(bitmap->GetKeyName()).second)
        hsStatusMessageF("D3D11 scene: rendered {} texture {} with {} draw calls.",
                         cube ? "reflection" : "wave transfer", bitmap->GetKeyName(), fImpl->fDrawCalls - drawCount);
    fImpl->fActiveRenderTexture = nullptr;
    fView.fRenderState = previousRenderState;
    SetSubDrawableTypeMask(previousSubDrawableMask);
    SetDrawableTypeMask(previousDrawableMask);
}

bool plDX11Pipeline::PrepareAvatarOutfit(const plClothingOutfit* outfit)
{
    return fImpl->PrepareAvatarOutfit(outfit);
}

void plDX11Pipeline::HideLocalAvatar(const plArmatureMod& avatar)
{
    const auto hide = [this](const plSceneObject* object) {
        const auto* draw = object ? object->GetDrawInterface() : nullptr;
        if (!draw)
            return;
        for (size_t i = 0; i < draw->GetNumDrawables(); ++i) {
            const auto* drawable = plDrawableSpans::ConvertNoRef(draw->GetDrawable(i));
            const auto meshIndex = draw->GetDrawableMeshIndex(i);
            if (!drawable || meshIndex == uint32_t(-1))
                continue;
            const auto& indices = drawable->GetDISpans(meshIndex);
            if (indices.IsMatrixOnly())
                continue;
            for (size_t j = 0; j < indices.GetCount(); ++j)
                fImpl->fHiddenAvatarSpans.insert(drawable->GetSpan(indices[j]));
        }
    };
    hide(avatar.GetTarget(0));
    for (uint8_t lod = 0; lod < plClothingItem::kMaxNumLODLevels; ++lod)
        hide(avatar.GetClothingSO(lod));
}

void plDX11Pipeline::BeginView(ID3D11RenderTargetView* target, const plViewTransform& view, const plPipeline& scene)
{
    fLightSource = &scene;
    SetViewTransform(view);
    fView.SetDefaultFog(scene.GetDefaultFogEnviron());
    fImpl->BeginView(target, view, scene.GetClearColor());
}

bool plDX11Pipeline::BeginPuzzleView(ID3D11RenderTargetView* formatSource, const plPipeline& scene)
{
    if (!fImpl->CreatePuzzleTarget(formatSource))
        return false;
    auto view = scene.GetViewTransform();
    view.SetScreenSize(static_cast<uint16_t>(fImpl->fEyeWidth), static_cast<uint16_t>(fImpl->fEyeHeight));
    view.SetViewPort(0.f, 0.f, 1.f, 1.f);
    BeginView(fImpl->fPuzzleTarget.Get(), view, scene);
    return true;
}

void plDX11Pipeline::EndPuzzleView()
{
    EndView(fImpl->fPuzzleTarget.Get());
}

void plDX11Pipeline::DrawPuzzleView(const hsMatrix44& toClip)
{
    fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, toClip, hsColorRGBA{ 1.f, 1.f, 1.f, 1.f },
                            fImpl->fPuzzleImage.Get());
}

void plDX11Pipeline::DrawMenuImage(plDynamicTextMap& image, const hsMatrix44& toClip)
{
    if (auto* texture = fImpl->GetBitmapTexture(&image)) {
        fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, toClip,
                                 hsColorRGBA{ 1.f, 1.f, 1.f, 1.f }, texture);
    }
}

void plDX11Pipeline::DrawLoadingPanel(plMipmap* image, float progress, const hsMatrix44& toClip)
{
    if (auto* texture = fImpl->GetBitmapTexture(image)) {
        hsMatrix44 art;
        const hsVector3 scale(.68f, .68f, 1.f);
        art.MakeScaleMat(&scale);
        const hsPoint3 center(0.f, .12f, 0.f);
        art.SetTranslate(&center);
        fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, toClip * art,
                                 hsColorRGBA{ 1.f, 1.f, 1.f, 1.f }, texture);
    }
    if (progress < 0.f)
        return;
    const auto bar = [&](float completion, const hsColorRGBA& color) {
        const hsVector3 scale(.75f * completion, .027f, 1.f);
        const hsPoint3 center(-.75f + scale.fX, -.76f, 0.f);
        hsMatrix44 transform;
        transform.MakeScaleMat(&scale);
        transform.SetTranslate(&center);
        fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, toClip * transform, color);
    };
    bar(1.f, hsColorRGBA{ .19f, .17f, .23f, 1.f });
    if (progress > 0.f)
        bar(progress, hsColorRGBA{ .62f, .59f, .67f, 1.f });
}

void plDX11Pipeline::DrawOverlay(const plRenderRequest& request, const hsMatrix44* displayProjection)
{
    const auto previousView = GetViewTransform();
    const uint32_t previousDrawableMask = GetDrawableTypeMask();
    const uint32_t previousSubDrawableMask = fView.GetSubDrawableTypeMask();
    const uint32_t previousRenderState = fView.fRenderState;
    const plFogEnvironment previousFog = fView.GetDefaultFog();
    if (displayProjection)
        SetViewTransform(request.GetViewTransform());
    SetDrawableTypeMask(request.GetDrawableMask());
    SetSubDrawableTypeMask(request.GetSubDrawableMask());
    fView.fRenderState = request.GetRenderState();
    plFogEnvironment fog;
    if (request.GetFogStart() >= 0.f) {
        const float end = request.GetYon();
        fog.Set(end * (1.f - request.GetFogStart()), end, 1.f, &request.GetClearColor());
    }
    fView.SetDefaultFog(fog);
    // In-world dialogs use the eye view and share the surrounding scene depth.
    if (displayProjection)
        fImpl->fContext->ClearDepthStencilView(fImpl->GetEyeDepth(), D3D11_CLEAR_DEPTH, request.GetClearDepth(), 0);
    fImpl->fDisplayProjection = displayProjection;
    request.GetPageTreeMgr()->Render(this);
    fImpl->fDisplayProjection = nullptr;
    SetViewTransform(previousView);
    SetDrawableTypeMask(previousDrawableMask);
    SetSubDrawableTypeMask(previousSubDrawableMask);
    fView.fRenderState = previousRenderState;
    fView.SetDefaultFog(previousFog);
}

void plDX11Pipeline::DrawCursor(const hsMatrix44& cursorToClip, bool pressed, bool dark)
{
    const float shade = dark ? .12f : 1.f;
    fImpl->DrawScreenOverlay(fImpl->fCursor.Get(), kCursorSegments * (pressed ? 9 : 6), cursorToClip,
                             hsColorRGBA{ shade, shade, shade, 1.f });
}

void plDX11Pipeline::DrawTeleportGuide(const std::vector<hsPoint3>& arc, const hsMatrix44& simToWorld,
                                      const hsPoint3* landing, const hsVector3* normal, const hsPoint3* voidWarning,
                                      const hsPoint3* ladder, const hsPoint3* swimMarker, bool water)
{
    if (arc.size() < 2)
        return;
    const auto& view = GetViewTransform();
    const auto eye = view.GetCameraToWorld().GetTranslate();
    const auto worldToClip = view.GetWorldToNDC();
    const hsColorRGBA warningColor{ 1.f, .69f, .12f, 1.f };
    const hsColorRGBA color = landing || ladder || swimMarker ? hsColorRGBA{ .12f, .93f, 1.f, .95f }
        : voidWarning ? warningColor : hsColorRGBA{ 1.f, .34f, .16f, .9f };
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(fImpl->fContext->Map(fImpl->fTeleportArc.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return;
    auto* vertices = static_cast<SceneVertex*>(map.pData);
    UINT count = 0;
    const size_t segments = std::min<size_t>(arc.size() - 1, kTeleportArcSegments);
    for (size_t i = 0; i < segments; ++i) {
        const auto start = simToWorld * arc[i];
        const auto end = simToWorld * arc[i + 1];
        auto width = hsVector3(&end, &start) % hsVector3(&eye, &start);
        if (width.MagnitudeSquared() < 1.e-6f)
            continue;
        width.Normalize();
        width *= .035f;
        const hsPoint3 quad[]{ start - width, start + width, end + width,
                               start - width, end + width, end - width };
        for (const auto& point : quad)
            vertices[count++] = SceneVertex{ { point.fX, point.fY, point.fZ }, 0xffffffffu, {} };
    }
    fImpl->fContext->Unmap(fImpl->fTeleportArc.Get(), 0);
    if (count)
        fImpl->DrawScreenOverlay(fImpl->fTeleportArc.Get(), count, worldToClip, color, nullptr, false, true);

    if (landing && normal) {
        auto right = hsVector3(0.f, 1.f, 0.f) % *normal;
        right.Normalize();
        constexpr float kRadius = .8f;
        const auto position = *landing + *normal * .045f;
        const auto up = (*normal % right) * kRadius;
        right *= kRadius;
        hsMatrix44 ring;
        ring.Reset();
        for (size_t row = 0; row < 3; ++row) {
            ring.fMap[row][0] = right[row];
            ring.fMap[row][1] = up[row];
        }
        ring.SetTranslate(&position);
        fImpl->DrawScreenOverlay(fImpl->fCursor.Get(), kCursorSegments * 6,
                                 worldToClip * simToWorld * ring, color, nullptr, false, true);
    }
    if (voidWarning) {
        auto billboard = view.GetCameraToWorld();
        const auto warningPosition = simToWorld * *voidWarning;
        billboard.SetTranslate(&warningPosition);
        const auto toClip = worldToClip * billboard;
        fImpl->DrawScreenOverlay(fImpl->fTeleportWarning.Get(), 3, toClip, warningColor, nullptr, false, true);
        fImpl->DrawScreenOverlay(fImpl->fTeleportWarning.Get(), 12, toClip, hsColorRGBA{ .1f, .05f, 0.f, 1.f },
                                 nullptr, false, true, 3);
    }
    if (ladder) {
        auto billboard = view.GetCameraToWorld();
        auto point = simToWorld * *ladder;
        const hsVector3 towardEye(&eye, &point);
        if (towardEye.MagnitudeSquared() > .04f)
            point += towardEye * (.15f / towardEye.Magnitude());
        billboard.SetTranslate(&point);
        fImpl->DrawScreenOverlay(fImpl->fTeleportLadder.Get(), 30, worldToClip * billboard,
                                 color, nullptr, false, true);
    }
    if (swimMarker) {
        auto billboard = view.GetCameraToWorld();
        auto point = simToWorld * *swimMarker;
        point.fZ += .55f;
        billboard.SetTranslate(&point);
        constexpr unsigned kStrokeVertices = kSwimIconSteps * 6;
        fImpl->DrawScreenOverlay(fImpl->fTeleportSwim.Get(), water ? 2 * kStrokeVertices : kStrokeVertices,
                                 worldToClip * billboard, color, nullptr, false, true,
                                 water ? 0 : 2 * kStrokeVertices);
    }
}

void plDX11Pipeline::DrawScreenFade(float opacity)
{
    if (opacity > 0.f)
        fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, hsMatrix44::IdentityMatrix(),
                                 hsColorRGBA{ 0.f, 0.f, 0.f, std::clamp(opacity, 0.f, 1.f) });
}

void plDX11Pipeline::DrawMotionVignette(float opacity)
{
    if (opacity > .005f)
        fImpl->DrawScreenOverlay(fImpl->fClothingQuad.Get(), 6, hsMatrix44::IdentityMatrix(),
                                 hsColorRGBA{ 0.f, 0.f, 0.f, opacity }, nullptr, true);
}

bool plDX11Pipeline::DrawAvatarHand(plDrawableSpans* drawable, const plDISpanIndex& indices,
                                    const hsMatrix44& handDelta)
{
    const auto& spans = drawable->GetSpanArray();
    const auto& view = GetViewTransform();
    const auto worldToClip = view.GetWorldToNDC() * handDelta;
    const uint32_t before = fImpl->fDrawCalls;
    for (size_t i = 0; i < indices.GetCount(); ++i) {
        const uint32_t index = indices[i];
        if (index < spans.size() && (spans[index]->fTypeMask & plSpan::kIcicleSpan))
            fImpl->DrawSpan(drawable, static_cast<const plIcicle&>(*spans[index]), index, worldToClip,
                            view, fView.GetDefaultFog(), true, true, false);
    }
    return before != fImpl->fDrawCalls;
}

uint32_t plDX11Pipeline::GetDrawCount() const
{
    return fImpl->fDrawCalls;
}

void plDX11Pipeline::EndView(ID3D11RenderTargetView* target)
{
    const std::array<ID3D11ShaderResourceView*, kTextureSlots> nullTextures{};
    fImpl->fContext->PSSetShaderResources(0, static_cast<UINT>(nullTextures.size()), nullTextures.data());
    fImpl->fContext->OMSetRenderTargets(0, nullptr, nullptr);
    fImpl->ResolveEye(target);
    fLightSource = nullptr;
}

plLightInfo* plDX11Pipeline::GetRegisteredLights() const
{
    return fLightSource ? fLightSource->GetRegisteredLights() : nullptr;
}

bool plDX11Pipeline::PreRender(plDrawable* drawable, std::vector<int16_t>& visList, plVisMgr* visMgr)
{
    plDrawableSpans* spans = plDrawableSpans::ConvertNoRef(drawable);
    visList.clear();
    if (spans && (spans->GetType() & GetDrawableTypeMask())) {
        fView.GetVisibleSpans(spans, visList, visMgr);
        if (!fImpl->fHiddenAvatarSpans.empty()) {
            const auto& hidden = fImpl->fHiddenAvatarSpans;
            visList.erase(std::remove_if(visList.begin(), visList.end(), [&hidden, spans](int16_t index) {
                return hidden.find(spans->GetSpan(index)) != hidden.end();
            }), visList.end());
        }
    }
    return !visList.empty();
}

bool plDX11Pipeline::PrepForRender(plDrawable* drawable, std::vector<int16_t>& visList, plVisMgr* visMgr)
{
    auto* spans = plDrawableSpans::ConvertNoRef(drawable);
    if (!spans || visList.empty())
        return false;
    ICheckLighting(spans, visList, visMgr);
    if (spans->GetNativeProperty(plDrawable::kPropSortFaces)) {
        std::vector<int16_t> particles;
        for (int16_t index : visList) {
            const auto* span = spans->GetSpan(index);
            if ((span->fTypeMask & plSpan::kParticleSpan) && !(span->fProps & plSpan::kPropNoDraw))
                particles.push_back(index);
        }
        if (!particles.empty())
            spans->SortVisibleSpans(particles, this);
    }
    return true;
}

void plDX11Pipeline::RenderSpans(plDrawableSpans* drawable, const std::vector<int16_t>& visList)
{
    const auto& spans = drawable->GetSpanArray();
    const auto& view = GetViewTransform();
    const auto& worldToClip = view.GetWorldToNDC();
    const bool baseOnly = (fView.fRenderState & kRenderBaseLayerOnly) != 0;
    const bool useLights = (fView.fRenderState & kRenderNoLights) == 0;
    const bool useProjectors = useLights && (fView.fRenderState & kRenderNoProjection) == 0;
    for (int16_t index : visList) {
        plSpan& span = *spans[index];
        if (!(span.fTypeMask & plSpan::kIcicleSpan) || (span.fProps & plSpan::kPropNoDraw))
            continue;
        if (span.fTypeMask & plSpan::kParticleSpan)
            plParticleFiller::FillParticles(this, drawable, static_cast<plParticleSpan*>(&span));
        fImpl->DrawSpan(drawable, static_cast<const plIcicle&>(span), index, worldToClip,
                        view, fView.GetDefaultFog(), false, baseOnly, useLights, useProjectors);
    }
}
