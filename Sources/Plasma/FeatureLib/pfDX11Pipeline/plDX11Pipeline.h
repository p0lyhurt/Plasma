/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools
Copyright (C) 2011 Cyan Worlds, Inc.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#ifndef plDX11Pipeline_inc
#define plDX11Pipeline_inc

#include "plPipeline/plNullPipeline.h"

#include <memory>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
class plRenderRequest;
class plDynamicTextMap;
class plArmatureMod;
class plClothingOutfit;
class plDISpanIndex;

// A scene pipeline for externally owned D3D11 render targets. The scene tree
// can drive it independently of the desktop pipeline and its device resources.
class plDX11Pipeline final : public plNullPipeline
{
    struct Impl;
    std::unique_ptr<Impl> fImpl;
    const plPipeline* fLightSource{ nullptr };

public:
    plDX11Pipeline();
    ~plDX11Pipeline() override;

    bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, uint32_t width, uint32_t height,
                    bool legacyColor);
    void SetGraphicsQuality(int samples, int anisotropy);
    void StartFrame();
    static bool SupportsRenderTexture(const plRenderRequest& request);
    void DrawRenderTexture(const plRenderRequest& request, plPageTreeMgr& pages, const plPipeline& scene);
    bool PrepareAvatarOutfit(const plClothingOutfit* outfit);
    void HideLocalAvatar(const plArmatureMod& avatar);
    void BeginView(ID3D11RenderTargetView* target, const plViewTransform& view, const plPipeline& scene);
    bool BeginPuzzleView(ID3D11RenderTargetView* formatSource, const plPipeline& scene);
    void EndPuzzleView();
    void DrawPuzzleView(const hsMatrix44& toClip);
    void DrawMenuImage(plDynamicTextMap& image, const hsMatrix44& toClip);
    void DrawLoadingPanel(plMipmap* image, float progress, const hsMatrix44& toClip);
    void DrawOverlay(const plRenderRequest& request, const hsMatrix44* displayProjection);
    void DrawCursor(const hsMatrix44& cursorToClip, bool pressed, bool dark = false);
    void DrawTeleportGuide(const std::vector<hsPoint3>& arc, const hsMatrix44& simToWorld,
                           const hsPoint3* landing, const hsVector3* normal, const hsPoint3* voidWarning,
                           const hsPoint3* ladder, const hsPoint3* swimMarker, bool water);
    void DrawScreenFade(float opacity);
    void DrawMotionVignette(float opacity);
    bool DrawAvatarHand(plDrawableSpans* drawable, const plDISpanIndex& indices, const hsMatrix44& handDelta);
    uint32_t GetDrawCount() const;
    void EndView(ID3D11RenderTargetView* target);
    plLightInfo* GetRegisteredLights() const override;

    bool PreRender(plDrawable* drawable, std::vector<int16_t>& visList, plVisMgr* visMgr = nullptr) override;
    bool PrepForRender(plDrawable* drawable, std::vector<int16_t>& visList, plVisMgr* visMgr = nullptr) override;
    void RenderSpans(plDrawableSpans* drawable, const std::vector<int16_t>& visList) override;
};

#endif // plDX11Pipeline_inc
