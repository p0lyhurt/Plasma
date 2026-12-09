/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#include "plOpenXRSettingsPanel.h"

#include "HeadSpin.h"
#include "pfPython/cyMisc.h"
#include "plFileSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <string_theory/format>

namespace
{
using Settings = cyMisc::VRSettings;

constexpr int kSize = 512;
constexpr int kMargin = 24;
constexpr int kSliderStartY = 72;
constexpr int kSliderRow = 58;
constexpr int kTrackStart = 36;
constexpr int kSliderColumns = 2;
constexpr int kSliderGap = 12;
constexpr int kSliderWidth = (kSize - 2 * kMargin - kSliderGap) / kSliderColumns;
constexpr int kSliderPitch = kSliderWidth + kSliderGap;
constexpr int kTrackWidth = kSliderWidth - 24;
constexpr int kToggleStartY = 251;
constexpr int kToggleRow = 29;
constexpr int kButtonsY = 438;
constexpr int kButtonWidth = 144;
constexpr int kButtonHeight = 46;
constexpr int kButtonGap = 16;

struct Slider
{
    const char* fLabel;
    const char* fUnit;
    int Settings::* fValue;
    int fMin;
    int fMax;
    int fStep;
};

constexpr std::array kSliders{
    Slider{ "Snap angle", "\xc2\xb0", &Settings::fSnapDegrees, 15, 90, 5 },
    Slider{ "Smooth-turn speed", " \xc2\xb0/s", &Settings::fSmoothDegreesPerSecond, 30, 180, 5 },
    Slider{ "Seated height", " cm", &Settings::fSeatedHeightCm, -40, 40, 1 },
    Slider{ "Mini-KI size", "%", &Settings::fMiniKISizePercent, 60, 160, 5 },
    Slider{ "Camera transition", " ms", &Settings::fCameraTransitionMs, 200, 1500, 50 },
    Slider{ "Motion smoothing", " ms", &Settings::fInteractionSmoothingMs, 0, 500, 25 },
};

struct Toggle
{
    const char* fLabel;
    bool Settings::* fValue;
};

constexpr std::array kToggles{
    Toggle{ "Head-directed movement", &Settings::fHeadSteering },
    Toggle{ "Snap turning", &Settings::fSnapTurning },
    Toggle{ "Camera follows avatar during interactions", &Settings::fFollowAnimations },
    Toggle{ "Motion vignette", &Settings::fMotionVignette },
    Toggle{ "Left-hand pointer", &Settings::fLeftHandPointer },
    Toggle{ "Teleport movement", &Settings::fTeleportMovement },
};

constexpr std::array kButtons{ "Recenter view", "Resume Uru", "Go Back" };
constexpr int kFirstToggle = static_cast<int>(kSliders.size());
constexpr int kSliderRows = (kFirstToggle + kSliderColumns - 1) / kSliderColumns;
constexpr int kFirstButton = kFirstToggle + static_cast<int>(kToggles.size());

constexpr int SliderLeft(int index)
{
    return kMargin + (index % kSliderColumns) * kSliderPitch;
}

int HitControl(float x, float y)
{
    if (x < kMargin || x >= kSize - kMargin)
        return -1;
    if (y >= kSliderStartY && y < kSliderStartY + kSliderRow * kSliderRows) {
        const int offset = static_cast<int>(x - kMargin);
        const int index = (static_cast<int>(y - kSliderStartY) / kSliderRow) * kSliderColumns + offset / kSliderPitch;
        if (offset % kSliderPitch < kSliderWidth && index < kFirstToggle)
            return index;
        return -1;
    }
    if (y >= kToggleStartY && y < kToggleStartY + kToggleRow * static_cast<int>(kToggles.size()))
        return kFirstToggle + static_cast<int>(y - kToggleStartY) / kToggleRow;
    if (y >= kButtonsY && y < kButtonsY + kButtonHeight) {
        const int offset = static_cast<int>(x - kMargin);
        if (offset % (kButtonWidth + kButtonGap) < kButtonWidth)
            return kFirstButton + offset / (kButtonWidth + kButtonGap);
    }
    return -1;
}

plFileName SettingsFile(const char* name)
{
    return plFileName::Join(plFileSystem::GetInitPath(), name);
}
}

void plOpenXRSettingsPanel::LoadSettings()
{
    auto& settings = cyMisc::fVRSettings;
    char line[128];
    auto* file = plFileSystem::Open(SettingsFile("vr-options.cfg"), "r");
    if (!file)
        return;
    const bool read = std::fgets(line, sizeof(line), file) != nullptr;
    std::fclose(file);
    if (!read)
        return;

    std::istringstream stream(line);
    std::array<int, kToggles.size() + kSliders.size()> values{};
    size_t count = 0;
    while (count < values.size() && stream >> values[count])
        ++count;
    stream >> std::ws;
    // Older files contain the first three switches, or four switches plus three sliders.
    constexpr size_t savedSwitches = 4;
    constexpr size_t legacySliders = 3;
    const size_t legacySize = savedSwitches + legacySliders;
    const size_t beforeTeleport = values.size() - 1;
    const size_t switches = count == 3 ? count : savedSwitches;
    if (!stream.eof() || (count != 3 && count != legacySize && count != legacySize + 1 &&
                         count != beforeTeleport && count != values.size()) ||
        (count > legacySize && values[legacySize] != 0 && values[legacySize] != 1) ||
        (count == values.size() && values.back() != 0 && values.back() != 1) ||
        !std::all_of(values.begin(), values.begin() + switches, [](int value) { return value == 0 || value == 1; }))
        return;

    for (size_t i = 0; i < switches; ++i)
        settings.*kToggles[i].fValue = values[i] != 0;
    if (count >= legacySize) {
        for (size_t i = 0; i < legacySliders; ++i) {
            const auto& slider = kSliders[i];
            settings.*slider.fValue = std::clamp(values[savedSwitches + i], slider.fMin, slider.fMax);
        }
    }
    settings.fLeftHandPointer = count > legacySize && values[legacySize] == 1;
    if (count >= beforeTeleport) {
        for (size_t i = legacySliders; i < kSliders.size(); ++i) {
            const auto& slider = kSliders[i];
            settings.*slider.fValue = std::clamp(values[savedSwitches + i + 1], slider.fMin, slider.fMax);
        }
    }
    settings.fTeleportMovement = count == values.size() && values.back() == 1;
}

void plOpenXRSettingsPanel::SaveChanges()
{
    if (!fUnsaved)
        return;

    const auto& settings = cyMisc::fVRSettings;
    const auto temporary = SettingsFile("vr-options.cfg.tmp");
    if (auto* file = plFileSystem::Open(temporary, "w")) {
        const bool wrote = std::fprintf(file, "%d %d %d %d %d %d %d %d %d %d %d %d\n", settings.fHeadSteering,
                                        settings.fSnapTurning, settings.fFollowAnimations, settings.fMotionVignette,
                                        settings.fSnapDegrees, settings.fSmoothDegreesPerSecond, settings.fSeatedHeightCm,
                                        settings.fLeftHandPointer, settings.fMiniKISizePercent,
                                        settings.fCameraTransitionMs, settings.fInteractionSmoothingMs,
                                        settings.fTeleportMovement) > 0;
        if (std::fclose(file) == 0 && wrote && plFileSystem::Move(temporary, SettingsFile("vr-options.cfg"))) {
            fUnsaved = false;
            return;
        }
    }
    hsStatusMessage("OpenXR: could not save VR comfort settings.");
}

plDynamicTextMap& plOpenXRSettingsPanel::GetImage()
{
    if (!fDirty)
        return fImage;
    if (fImage.GetVisibleWidth() == 0)
        fImage.Create(kSize, kSize, false);

    hsColorRGBA background{ .90f, .85f, .75f, 1.f };
    hsColorRGBA surface{ .96f, .93f, .86f, 1.f };
    hsColorRGBA hover{ .87f, .91f, .89f, 1.f };
    hsColorRGBA ink{ .18f, .15f, .11f, 1.f };
    hsColorRGBA accent{ .14f, .34f, .38f, 1.f };
    hsColorRGBA track{ .57f, .54f, .47f, 1.f };
    hsColorRGBA light{ .99f, .98f, .95f, 1.f };
    const auto& settings = cyMisc::fVRSettings;
    const auto drawText = [this](int x, int y, const ST::string& text) {
        fImage.DrawString(x, y, text.to_wchar().data());
    };
    const auto highlighted = [this](int index) { return fHover == index || fCaptured == index; };
    fImage.ClearToColor(background);
    fImage.FrameRect(4, 4, kSize - 8, kSize - 8, track);
    fImage.SetJustify(plDynamicTextMap::kLeftJustify);
    fImage.SetFont("Arial", 24);
    fImage.SetTextColor(ink);
    drawText(kMargin, 24, "VR Settings");
    fImage.SetFont("Arial", 13);

    for (int i = 0; i < kFirstToggle; ++i) {
        const auto& slider = kSliders[i];
        const auto value = settings.*slider.fValue;
        const int y = kSliderStartY + (i / kSliderColumns) * kSliderRow;
        const int left = SliderLeft(i);
        const int trackStart = left + 12;
        fImage.FillRect(left, y, kSliderWidth, kSliderRow - 5, highlighted(i) ? hover : surface);
        const auto label = ST::format("{}{}", value, slider.fUnit);
        const ST::string title(slider.fLabel);
        const int valueX = trackStart + kTrackWidth - fImage.CalcStringWidth(label);
        const bool oneLine = trackStart + fImage.CalcStringWidth(title) + 8 <= valueX;
        if (oneLine) {
            drawText(trackStart, y + 6, title);
            drawText(valueX, y + 6, label);
        } else {
            drawText(trackStart, y + 1, title);
            drawText(valueX, y + 16, label);
        }
        const int knob = trackStart + (value - slider.fMin) * kTrackWidth / (slider.fMax - slider.fMin);
        const int trackY = y + (oneLine ? 36 : 43);
        fImage.FillRect(trackStart, trackY, kTrackWidth, 3, track);
        fImage.FillRect(knob - 5, trackY - 6, 11, 15, accent);
    }
    fImage.SetFont("Arial", 15);
    constexpr int kToggleHeight = kToggleRow - 4;
    constexpr int kCheckSize = 19;
    for (int i = 0; i < static_cast<int>(kToggles.size()); ++i) {
        const auto& toggle = kToggles[i];
        const int y = kToggleStartY + i * kToggleRow;
        const int checkY = y + (kToggleHeight - kCheckSize) / 2;
        const bool enabled = settings.*toggle.fValue;
        fImage.FillRect(kMargin, y, kSize - 2 * kMargin, kToggleHeight, highlighted(kFirstToggle + i) ? hover : surface);
        fImage.FillRect(kTrackStart, checkY, kCheckSize, kCheckSize, enabled ? accent : light);
        fImage.FrameRect(kTrackStart, checkY, kCheckSize, kCheckSize, accent);
        if (enabled) {
            for (int j = 0; j < 5; ++j)
                fImage.FillRect(kTrackStart + 4 + j, checkY + 8 + j, 2, 3, light);
            for (int j = 0; j < 8; ++j)
                fImage.FillRect(kTrackStart + 8 + j, checkY + 12 - j, 2, 3, light);
        }
        const ST::string label(toggle.fLabel);
        uint16_t labelHeight;
        fImage.CalcStringWidth(label, &labelHeight);
        drawText(kTrackStart + 32, y + std::max(0, (kToggleHeight - labelHeight) / 2), label);
    }
    fImage.SetFont("Arial", 16);
    for (int i = 0; i < static_cast<int>(kButtons.size()); ++i) {
        const int x = kMargin + i * (kButtonWidth + kButtonGap);
        const bool resume = i == 1;
        fImage.FillRect(x, kButtonsY, kButtonWidth, kButtonHeight, resume ? accent : highlighted(kFirstButton + i) ? hover : surface);
        fImage.FrameRect(x, kButtonsY, kButtonWidth, kButtonHeight, accent);
        fImage.SetTextColor(resume ? light : ink);
        drawText(x + (kButtonWidth - fImage.CalcStringWidth(ST::string(kButtons[i]))) / 2, kButtonsY + 12, kButtons[i]);
    }
    fImage.FlushToHost();
    fDirty = false;
    return fImage;
}

plOpenXRSettingsPanel::Action plOpenXRSettingsPanel::UpdatePointer(
    const std::optional<hsPoint3>& point, bool pressed, bool held)
{
    const float x = point ? point->fX * kSize : -1.f;
    const int hover = point ? HitControl(x, point->fY * kSize) : -1;
    if (fHover != hover || pressed) {
        fHover = hover;
        fDirty = true;
    }
    if (pressed)
        fCaptured = hover;

    auto& settings = cyMisc::fVRSettings;
    if (fCaptured >= 0 && fCaptured < kFirstToggle && point) {
        const auto& slider = kSliders[fCaptured];
        const float fraction = std::clamp((x - SliderLeft(fCaptured) - 12.f) / kTrackWidth, 0.f, 1.f);
        const int value = std::clamp(slider.fMin + slider.fStep * static_cast<int>(
            std::round(fraction * (slider.fMax - slider.fMin) / slider.fStep)), slider.fMin, slider.fMax);
        if (settings.*slider.fValue != value) {
            settings.*slider.fValue = value;
            fDirty = fUnsaved = true;
        }
    }

    if (held || fCaptured < 0)
        return Action::None;

    const int released = fCaptured;
    fCaptured = -1;
    fDirty = true;
    if (released == hover && released >= kFirstToggle && released < kFirstButton) {
        const auto field = kToggles[released - kFirstToggle].fValue;
        settings.*field = !(settings.*field);
        fUnsaved = true;
    }
    SaveChanges();
    if (released != hover)
        return Action::None;
    if (released == kFirstButton)
        settings.fRecenterRequested = true;
    if (released == kFirstButton + 1)
        return Action::Resume;
    if (released == kFirstButton + 2)
        return Action::Back;
    return Action::None;
}

void plOpenXRSettingsPanel::Close()
{
    SaveChanges();
    fHover = fCaptured = -1;
    fDirty = true;
}
