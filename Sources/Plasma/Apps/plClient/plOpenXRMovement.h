/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools
Copyright (C) 2011 Cyan Worlds, Inc.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#ifndef plOpenXRMovement_inc
#define plOpenXRMovement_inc

#include <memory>

class plPipeline;
class plPageTreeMgr;
class plRenderRequest;
class pfKIMsg;

class plOpenXRMovement
{
    struct Impl;
    std::unique_ptr<Impl> fImpl;

public:
    plOpenXRMovement();
    ~plOpenXRMovement();

    plOpenXRMovement(const plOpenXRMovement&) = delete;
    plOpenXRMovement& operator=(const plOpenXRMovement&) = delete;

    bool Initialize();
    void SetGraphicsQuality(int samples, int anisotropy);
    void Update();
    void PrepareSimulation();
    void FinishSimulation();
    void UpdateInteraction();
    void HandleKIMessage(const pfKIMsg& message);
    void AddOverlay(plRenderRequest* request);
    void AddRenderTexture(plRenderRequest* request);
    void FinishFrame(plPageTreeMgr* pages, plPipeline* desktop);
    void DrawLoadingFrame(plPipeline& desktop);
    void DrawControllers(plPipeline* pipeline);
    void Shutdown();
};

#endif // plOpenXRMovement_inc
