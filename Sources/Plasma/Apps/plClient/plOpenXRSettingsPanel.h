/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#ifndef plOpenXRSettingsPanel_inc
#define plOpenXRSettingsPanel_inc

#include "hsGeometry3.h"
#include "plGImage/plDynamicTextMap.h"

#include <optional>

class plOpenXRSettingsPanel
{
public:
    enum class Action { None, Back, Resume };

    static constexpr float kHeightInMenu = .94f;
    static void LoadSettings();
    plDynamicTextMap& GetImage();
    Action UpdatePointer(const std::optional<hsPoint3>& point, bool pressed, bool held);
    void Close();

private:
    void SaveChanges();

    plDynamicTextMap fImage;
    int fHover = -1;
    int fCaptured = -1;
    bool fDirty = true;
    bool fUnsaved = false;
};

#endif
