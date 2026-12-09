/*==LICENSE==*

CyanWorlds.com Engine - MMOG client, server and tools
Copyright (C) 2011 Cyan Worlds, Inc.

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

*==LICENSE==*/

#define XR_USE_GRAPHICS_API_D3D11

#include "plOpenXRMovement.h"
#include "plOpenXRSettingsPanel.h"
#include "plClient.h"

#include "HeadSpin.h"
#include "hsColorRGBA.h"
#include "hsQuat.h"
#include "hsResMgr.h"
#include "pfCamera/plVirtualCamNeu.h"
#include "pfDX11Pipeline/plDX11Pipeline.h"
#include "pfGameGUIMgr/pfGameGUIMgr.h"
#include "pfGameGUIMgr/pfGUIDialogMod.h"
#include "pfGameGUIMgr/pfGUIControlMod.h"
#include "pfGameGUIMgr/pfGUIButtonMod.h"
#include "pfGameGUIMgr/pfGUICheckBoxCtrl.h"
#include "pfGameGUIMgr/pfGUIDragBarCtrl.h"
#include "pfMessage/pfKIMsg.h"
#include "pnMessage/plSoundMsg.h"
#include "pnSceneObject/plAudioInterface.h"
#include "plResMgr/plKeyFinder.h"
#include "pfPython/plPythonFileMod.h"
#include "pfPython/cyMisc.h"
#include "plAgeLoader/plAgeLoader.h"
#include "plAvatar/plAnimStage.h"
#include "plAvatar/plArmatureMod.h"
#include "plAvatar/plAvBrainGeneric.h"
#include "plAvatar/plAvBrainHuman.h"
#include "plAvatar/plAvBrainSwim.h"
#include "plAvatar/plAvatarClothing.h"
#include "plAvatar/plAvatarMgr.h"
#include "plAvatar/plPhysicalControllerCore.h"
#include "plAvatar/plSwimRegion.h"
#include "plClientResMgr/plClientResMgr.h"
#include "plProgressMgr/plProgressMgr.h"
#include "plDrawable/plAccessGeometry.h"
#include "plDrawable/plAccessSpan.h"
#include "plDrawable/plDrawableGenerator.h"
#include "plDrawable/plDrawableSpans.h"
#include "plDrawable/plInstanceDrawInterface.h"
#include "plInputCore/plAvatarInputInterface.h"
#include "plInputCore/plInputDevice.h"
#include "plInputCore/plInputManager.h"
#include "plInputCore/plSceneInputInterface.h"
#include "plMessage/plInputEventMsg.h"
#include "plNetClient/plNetLinkingMgr.h"
#include "plPipeline.h"
#include "plPipeline/plTransitionMgr.h"
#include "plScene/plPageTreeMgr.h"
#include "plScene/plPostEffectMod.h"
#include "plScene/plRenderRequest.h"
#include "plSurface/hsGMaterial.h"
#include "plSurface/plLayer.h"
#include "pnInputCore/plInputMap.h"
#include "pnNetCommon/plNetApp.h"
#include "pnSceneObject/plCoordinateInterface.h"
#include "pnSceneObject/plDrawInterface.h"
#include "pnSceneObject/plSceneObject.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
constexpr const char* kD3D11Extension = XR_KHR_D3D11_ENABLE_EXTENSION_NAME;
constexpr const char* kFrameControllerExtension = "XR_VALVE_frame_controller_interaction";
constexpr const char* kFrameControllerProfile = "/interaction_profiles/valve/frame_controller_valve";
constexpr float kMovementDeadzone = 0.25f;
constexpr float kTurnPressThreshold = .65f;
constexpr float kPlasmaUnitsPerMeter = 1.f / 0.3048f;
constexpr float kRadiansPerDegree = 0.01745329252f;
constexpr XrDuration kHandBlendDuration = 200'000'000; // 200 ms in OpenXR time
constexpr float kAnimatedHeadMaxAngularSpeed = 2.0943951f; // 120 degrees per second
constexpr float kRoomScaleDeadband = .015f * kPlasmaUnitsPerMeter;
constexpr float kRoomScaleMaxSample = .35f * kPlasmaUnitsPerMeter;
constexpr float kInteractionRange = 25.f;
constexpr float kScreenHalfWidth = 0.75f;
constexpr float kDisplayDistance = 5.f;
constexpr XrSpaceLocationFlags kTrackedPose = XR_SPACE_LOCATION_POSITION_VALID_BIT |
    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT |
    XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;

bool HasExtension(const std::vector<XrExtensionProperties>& extensions, const char* name)
{
    return std::any_of(extensions.begin(), extensions.end(), [name](const auto& extension) {
        return std::strcmp(extension.extensionName, name) == 0;
    });
}

bool SameLuid(const LUID& lhs, const LUID& rhs)
{
    return lhs.LowPart == rhs.LowPart && lhs.HighPart == rhs.HighPart;
}

void LogXrFailure(const char* operation, XrResult result)
{
    hsStatusMessageF("OpenXR movement: {} failed ({}).", operation, static_cast<int>(result));
}

hsQuat CameraRotation(const XrQuaternionf& orientation)
{
    // Reflect OpenXR's -Z forward to Plasma camera space's +Z forward.
    return hsQuat(-orientation.x, -orientation.y, orientation.z, orientation.w);
}

hsVector3 CameraPosition(const XrVector3f& position)
{
    return hsVector3(position.x, position.y, -position.z) * kPlasmaUnitsPerMeter;
}
}

struct plOpenXRMovement::Impl
{
    XrInstance fInstance{ XR_NULL_HANDLE };
    XrSystemId fSystemId{ XR_NULL_SYSTEM_ID };
    XrSession fSession{ XR_NULL_HANDLE };
    XrSpace fLocalSpace{ XR_NULL_HANDLE };
    XrSpace fHeadSpace{ XR_NULL_HANDLE };
    std::array<XrSpace, 2> fGripSpaces{};
    std::array<XrSpace, 2> fAimSpaces{};
    XrSwapchain fSwapchain{ XR_NULL_HANDLE };
    XrActionSet fActionSet{ XR_NULL_HANDLE };
    XrAction fLeftStickAction{ XR_NULL_HANDLE };
    XrAction fRightStickAction{ XR_NULL_HANDLE };
    XrAction fTriggerClickAction{ XR_NULL_HANDLE };
    XrAction fRunClickAction{ XR_NULL_HANDLE };
    XrAction fToggleViewAction{ XR_NULL_HANDLE };
    XrAction fOpenBookAction{ XR_NULL_HANDLE };
    XrAction fToggleKIAction{ XR_NULL_HANDLE };
    XrAction fTakeKIPictureAction{ XR_NULL_HANDLE };
    XrAction fOpenOptionsAction{ XR_NULL_HANDLE };
    XrAction fGripAction{ XR_NULL_HANDLE };
    XrAction fAimAction{ XR_NULL_HANDLE };
    XrPath fHandPaths[2]{ XR_NULL_PATH, XR_NULL_PATH };
    XrViewConfigurationType fViewType{ XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO };
    XrEnvironmentBlendMode fBlendMode{ XR_ENVIRONMENT_BLEND_MODE_OPAQUE };
    XrSessionState fSessionState{ XR_SESSION_STATE_UNKNOWN };

    ComPtr<ID3D11Device> fDevice;
    ComPtr<ID3D11DeviceContext> fContext;
    std::unique_ptr<plDX11Pipeline> fStereo;
    plOpenXRSettingsPanel fSettingsPanel;
    std::optional<hsPoint3> fSettingsCursor;
    std::optional<XrFrameState> fPendingFrame;
    std::optional<hsMatrix44> fStereoReference;
    std::optional<hsMatrix44> fLoadingAnchor;
    bool fUsingAuthoredView = false;
    std::optional<ST::string> fLoggedStereoAge;
    std::vector<hsRef<plRenderRequest>> fOverlays;
    std::vector<hsRef<plRenderRequest>> fRenderTextures;
    bool fLoggedWorldCursor{ false };
    bool fLoggedMenuCursor{ false };
    bool fLoggedHeadSteering{ false };
    bool fOutfitReady{ false };
    std::array<ST::string, 2> fLoggedHands;
    bool fLoggedWristKI{ false };
    std::array<const char*, 2> fHandFallback{};
    std::vector<XrViewConfigurationView> fViewConfig;
    std::vector<XrSwapchainImageD3D11KHR> fSwapchainImages;
    std::vector<ComPtr<ID3D11RenderTargetView>> fRenderTargets;

    bool fSessionRunning{ false };
    bool fFocused{ false };
    bool fInitialized{ false };
    bool fInitialViewSelected{ false };
    bool fWantsFirstPerson{ true };
    plArmatureMod* fLocalAvatar{ nullptr };

    std::optional<hsVector3> fTrackingCenter;
    hsMatrix44 fTrackingYawInverse;
    std::optional<hsVector3> fRoomScaleHead;
    std::optional<hsVector3> fLastRoomScaleHead;
    hsVector3 fPendingRoomScaleStep{ 0.f, 0.f, 0.f };
    hsVector3 fInterpolatingRoomScaleStep{ 0.f, 0.f, 0.f };
    hsVector3 fRoomScaleViewOffset{ 0.f, 0.f, 0.f };
    bool fSubmittedRoomScaleStep{ false };
    bool fLoggedRoomScale{ false };
    std::optional<XrVector2f> fTeleportStick;
    std::optional<hsMatrix44> fTeleportAim;
    bool fExitMoveStickArmed{ false };
    bool fExitTurnStickArmed{ false };
    bool fExitViewControl{ false };
    bool fTurnAfterViewExit{ false };
    enum class TeleportInput { Inactive, Ready, Aiming };
    TeleportInput fTeleportInput{ TeleportInput::Inactive };
    struct TeleportGuide
    {
        std::vector<hsPoint3> fArc;
        std::optional<plControllerHitRecord> fSurface;
        std::optional<hsPoint3> fDestination;
        std::optional<hsPoint3> fDropDestination;
        std::optional<plPhysicalControllerCore::LadderTeleport> fLadder;
        std::optional<plPhysicalControllerCore::SwimTeleport> fSwim;
        std::optional<plPhysicalControllerCore::SubworldTeleport> fTransition;
        hsVector3 fAimDirection;
        plKey fSubworld;
        hsMatrix44 fSimToWorld;
        std::optional<hsMatrix44> fAimInDestination;
    };
    std::optional<TeleportGuide> fTeleportGuide;
    std::optional<float> fLastHeadingSample;
    std::optional<XrTime> fRecenterTime;
    std::optional<hsMatrix44> fMenuAnchor;
    ST::string fLoggedPuzzle;
    using NexusTriangle = std::array<hsPoint3, 3>;
    std::vector<NexusTriangle> fNexusSurface;
    bool fLoggedNexusMiss{ false };
    std::optional<hsMatrix44> fNexusTrackingToWorld;
    std::optional<hsMatrix44> fNexusAimBeam;
    std::optional<hsMatrix44> fPanelAimBeam;
    plKey fNearbyMarker;
    int32_t fNearbyMarkerNumber{ 0 };
    struct PanelDrag
    {
        hsPoint3 fPoint;
        bool fActive{ false };
    };
    std::optional<PanelDrag> fPanelDrag;
    plKey fStandalonePointerDialog;
    std::optional<hsPoint3> fStandaloneCursor;
    bool fStandalonePointerDown{ false };
    std::optional<hsPoint3> fMiniKIPressedPoint;
    std::optional<hsVector3> fMiniKIOffset;
    std::optional<hsVector3> fJalakPanelOffset;
    std::optional<std::array<float, 4>> fPanelViewBounds;
    bool fNexusAimCanSelect{ false };
    std::optional<hsPoint3> fNexusCursor;
    std::optional<hsMatrix44> fHeadTransform;
    std::optional<hsMatrix44> fHeadToEye;
    std::optional<hsMatrix44> fBodyToEye;
    std::optional<hsMatrix44> fAnimatedTrackingOrigin;
    std::optional<hsMatrix44> fRenderedHeadOffset;
    std::optional<hsMatrix44> fFilteredAnimatedHead;
    std::optional<hsMatrix44> fHeadTransitionFrom;
    XrTime fHeadTransitionStart{ 0 };
    std::optional<XrTime> fLastAnimatedHeadUpdate;
    std::array<std::optional<hsMatrix44>, 2> fGripTransforms;
    struct HandPose
    {
        std::optional<hsMatrix44> fWrist;
        std::optional<hsMatrix44> fBlendFrom;
        std::optional<hsMatrix44> fDelta;
    };
    std::array<HandPose, 2> fHandPoses;
    bool fHandsFollowAnimation{ false };
    std::optional<XrTime> fHandBlendStart;
    std::optional<hsMatrix44> fAimTransform;
    std::optional<hsMatrix44> fFixedAimTransform;
    std::optional<hsMatrix44> fAimBeam;
    bool fAimCanSelect{ false };
    std::optional<bool> fRunClick;
    std::optional<bool> fViewClick;
    std::optional<bool> fBookClick;
    std::optional<bool> fKIClick;
    std::optional<bool> fKIPictureClick;
    std::optional<bool> fOptionsClick;
    size_t fPointerHand{ 1 };
    std::optional<bool> fPointerTrigger;
    bool fSelectPressed{ false };
    bool fPointerTriggerJumps{ false };
    bool fScreenPointerActive{ false };
    bool fScreenPointerDown{ false };
    std::array<bool, 3> fPoseTracked{};
    struct ControllerMarker
    {
        plDrawableSpans* fDrawable{ nullptr };
        uint32_t fSpan{ 0 };
        bool fDrawn{ false };
    };
    std::array<ControllerMarker, 2> fMarkers;
    std::array<ControllerMarker, 2> fBeamMarkers;

    bool fForward{ false };
    bool fBackward{ false };
    bool fStrafeLeft{ false };
    bool fStrafeRight{ false };
    bool fTurnLeft{ false };
    bool fTurnRight{ false };
    bool fSnapTurnArmed{ false };
    std::optional<XrTime> fLastComfortFrame;
    float fMotionVignette{ 0.f };
    bool fJump{ false };

    bool Initialize()
    {
        uint32_t extensionCount = 0;
        XrResult result = xrEnumerateInstanceExtensionProperties(nullptr, 0,
                                                                 &extensionCount, nullptr);
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateInstanceExtensionProperties(count)", result);
            return false;
        }

        std::vector<XrExtensionProperties> extensions(extensionCount,
            XrExtensionProperties{ XR_TYPE_EXTENSION_PROPERTIES });
        result = xrEnumerateInstanceExtensionProperties(nullptr, extensionCount,
                                                        &extensionCount, extensions.data());
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateInstanceExtensionProperties(list)", result);
            return false;
        }
        if (!HasExtension(extensions, kD3D11Extension) ||
            !HasExtension(extensions, kFrameControllerExtension)) {
            hsStatusMessage("OpenXR movement: SteamVR must expose D3D11 and Steam Frame controller extensions.");
            return false;
        }

        const char* enabledExtensions[] = { kD3D11Extension, kFrameControllerExtension };
        XrInstanceCreateInfo instanceInfo{ XR_TYPE_INSTANCE_CREATE_INFO };
        std::memcpy(instanceInfo.applicationInfo.applicationName, "Plasma Movement Spike",
                    sizeof("Plasma Movement Spike"));
        instanceInfo.applicationInfo.applicationVersion = 1;
        std::memcpy(instanceInfo.applicationInfo.engineName, "Plasma",
                    sizeof("Plasma"));
        instanceInfo.applicationInfo.engineVersion = 1;
        instanceInfo.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        instanceInfo.enabledExtensionCount = static_cast<uint32_t>(std::size(enabledExtensions));
        instanceInfo.enabledExtensionNames = enabledExtensions;
        result = xrCreateInstance(&instanceInfo, &fInstance);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateInstance(OpenXR 1.0)", result);
            return false;
        }

        XrSystemGetInfo systemInfo{ XR_TYPE_SYSTEM_GET_INFO };
        systemInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        result = xrGetSystem(fInstance, &systemInfo, &fSystemId);
        if (XR_FAILED(result)) {
            LogXrFailure("xrGetSystem(HMD)", result);
            return false;
        }

        PFN_xrGetD3D11GraphicsRequirementsKHR getRequirements = nullptr;
        result = xrGetInstanceProcAddr(fInstance, "xrGetD3D11GraphicsRequirementsKHR",
            reinterpret_cast<PFN_xrVoidFunction*>(&getRequirements));
        if (XR_FAILED(result) || getRequirements == nullptr) {
            LogXrFailure("xrGetInstanceProcAddr(D3D11 requirements)", result);
            return false;
        }
        XrGraphicsRequirementsD3D11KHR requirements{ XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR };
        result = getRequirements(fInstance, fSystemId, &requirements);
        if (XR_FAILED(result)) {
            LogXrFailure("xrGetD3D11GraphicsRequirementsKHR", result);
            return false;
        }

        if (!CreateDevice(requirements))
            return false;
        if (!CreateSession())
            return false;
        if (!CreateActions())
            return false;
        if (!CreateSpacesAndSwapchain())
            return false;

        fInitialized = true;
        hsStatusMessage("OpenXR movement: session initialized; left stick moves, right stick turns, trigger jumps.");
        return true;
    }

    bool CreateDevice(const XrGraphicsRequirementsD3D11KHR& requirements)
    {
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            hsStatusMessageF("OpenXR movement: CreateDXGIFactory1 failed ({}).", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT index = 0;
             SUCCEEDED(factory->EnumAdapters1(index, &adapter)); ++index) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && SameLuid(desc.AdapterLuid, requirements.adapterLuid))
                break;
            adapter.Reset();
        }
        if (!adapter) {
            hsStatusMessage("OpenXR movement: no DXGI adapter matches SteamVR's required adapter.");
            return false;
        }

        const D3D_FEATURE_LEVEL featureLevels[] = {
            D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
        };
        D3D_FEATURE_LEVEL selectedLevel{};
        HRESULT hrDevice = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, featureLevels,
            static_cast<UINT>(std::size(featureLevels)), D3D11_SDK_VERSION,
            &fDevice, &selectedLevel, &fContext);
        if (hrDevice == E_INVALIDARG) {
            hrDevice = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT, featureLevels + 1,
                static_cast<UINT>(std::size(featureLevels) - 1), D3D11_SDK_VERSION,
                &fDevice, &selectedLevel, &fContext);
        }
        if (FAILED(hrDevice)) {
            hsStatusMessageF("OpenXR movement: D3D11CreateDevice failed ({}).", hrDevice);
            return false;
        }
        if (selectedLevel < requirements.minFeatureLevel) {
            hsStatusMessage("OpenXR movement: D3D11 feature level is below the runtime requirement.");
            return false;
        }
        return true;
    }

    bool CreateSession()
    {
        XrGraphicsBindingD3D11KHR binding{ XR_TYPE_GRAPHICS_BINDING_D3D11_KHR };
        binding.device = fDevice.Get();
        XrSessionCreateInfo createInfo{ XR_TYPE_SESSION_CREATE_INFO };
        createInfo.next = &binding;
        createInfo.systemId = fSystemId;
        XrResult result = xrCreateSession(fInstance, &createInfo, &fSession);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateSession(D3D11)", result);
            return false;
        }
        return true;
    }

    bool CreateActions()
    {
        XrResult result = xrStringToPath(fInstance, "/user/hand/left", &fHandPaths[0]);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right", &fHandPaths[1]);
        if (XR_FAILED(result)) {
            LogXrFailure("xrStringToPath(hand)", result);
            return false;
        }

        XrActionSetCreateInfo setInfo{ XR_TYPE_ACTION_SET_CREATE_INFO };
        std::memcpy(setInfo.actionSetName, "plasma_movement", sizeof("plasma_movement"));
        std::memcpy(setInfo.localizedActionSetName, "Plasma Movement",
                    sizeof("Plasma Movement"));
        setInfo.priority = 0;
        result = xrCreateActionSet(fInstance, &setInfo, &fActionSet);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateActionSet", result);
            return false;
        }

        XrActionCreateInfo actionInfo{ XR_TYPE_ACTION_CREATE_INFO };
        actionInfo.actionType = XR_ACTION_TYPE_VECTOR2F_INPUT;
        actionInfo.countSubactionPaths = 2;
        actionInfo.subactionPaths = fHandPaths;
        std::memcpy(actionInfo.actionName, "left_move", sizeof("left_move"));
        std::memcpy(actionInfo.localizedActionName, "Move and Strafe",
                    sizeof("Move and Strafe"));
        result = xrCreateAction(fActionSet, &actionInfo, &fLeftStickAction);
        if (XR_SUCCEEDED(result)) {
            std::memcpy(actionInfo.actionName, "right_turn", sizeof("right_turn"));
            std::memcpy(actionInfo.localizedActionName, "Turn",
                        sizeof("Turn"));
            result = xrCreateAction(fActionSet, &actionInfo, &fRightStickAction);
        }

        XrActionCreateInfo triggerInfo{ XR_TYPE_ACTION_CREATE_INFO };
        triggerInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
        triggerInfo.countSubactionPaths = 2;
        triggerInfo.subactionPaths = fHandPaths;
        std::memcpy(triggerInfo.actionName, "jump", sizeof("jump"));
        std::memcpy(triggerInfo.localizedActionName, "Jump",
                    sizeof("Jump"));
        if (XR_SUCCEEDED(result))
            result = xrCreateAction(fActionSet, &triggerInfo, &fTriggerClickAction);
        triggerInfo.countSubactionPaths = 1;
        std::memcpy(triggerInfo.actionName, "run_toggle", sizeof("run_toggle"));
        std::memcpy(triggerInfo.localizedActionName, "Toggle Run", sizeof("Toggle Run"));
        if (XR_SUCCEEDED(result))
            result = xrCreateAction(fActionSet, &triggerInfo, &fRunClickAction);
        const auto createRightButton = [&](const char* name, const char* label, XrAction& action) {
            if (XR_FAILED(result))
                return;
            XrActionCreateInfo buttonInfo{ XR_TYPE_ACTION_CREATE_INFO };
            buttonInfo.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
            buttonInfo.countSubactionPaths = 1;
            buttonInfo.subactionPaths = &fHandPaths[1];
            std::memcpy(buttonInfo.actionName, name, std::strlen(name) + 1);
            std::memcpy(buttonInfo.localizedActionName, label, std::strlen(label) + 1);
            result = xrCreateAction(fActionSet, &buttonInfo, &action);
        };
        createRightButton("view_toggle", "Toggle First Person", fToggleViewAction);
        createRightButton("open_relto_book", "Open Relto Book", fOpenBookAction);
        createRightButton("toggle_ki", "Toggle KI", fToggleKIAction);
        createRightButton("take_ki_picture", "Take KI Picture", fTakeKIPictureAction);
        createRightButton("open_options", "Open Options", fOpenOptionsAction);
        XrActionCreateInfo gripInfo{ XR_TYPE_ACTION_CREATE_INFO };
        gripInfo.actionType = XR_ACTION_TYPE_POSE_INPUT;
        gripInfo.countSubactionPaths = 2;
        gripInfo.subactionPaths = fHandPaths;
        std::memcpy(gripInfo.actionName, "grip_pose", sizeof("grip_pose"));
        std::memcpy(gripInfo.localizedActionName, "Controller Grip", sizeof("Controller Grip"));
        if (XR_SUCCEEDED(result))
            result = xrCreateAction(fActionSet, &gripInfo, &fGripAction);
        std::memcpy(gripInfo.actionName, "aim_pose", sizeof("aim_pose"));
        std::memcpy(gripInfo.localizedActionName, "Controller Aim", sizeof("Controller Aim"));
        if (XR_SUCCEEDED(result))
            result = xrCreateAction(fActionSet, &gripInfo, &fAimAction);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateAction", result);
            return false;
        }

        XrPath profilePath = XR_NULL_PATH;
        XrPath leftStickPath = XR_NULL_PATH;
        XrPath rightStickPath = XR_NULL_PATH;
        XrPath leftTriggerPath = XR_NULL_PATH;
        XrPath rightTriggerPath = XR_NULL_PATH;
        XrPath leftGripPath = XR_NULL_PATH;
        XrPath rightGripPath = XR_NULL_PATH;
        XrPath runClickPath = XR_NULL_PATH;
        XrPath viewClickPath = XR_NULL_PATH;
        XrPath bookClickPath = XR_NULL_PATH;
        XrPath kiClickPath = XR_NULL_PATH;
        XrPath kiPictureClickPath = XR_NULL_PATH;
        XrPath optionsClickPath = XR_NULL_PATH;
        XrPath leftAimPath = XR_NULL_PATH;
        XrPath rightAimPath = XR_NULL_PATH;
        result = xrStringToPath(fInstance, kFrameControllerProfile, &profilePath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/left/input/thumbstick",
                                    &leftStickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/thumbstick",
                                    &rightStickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/left/input/trigger/click",
                                    &leftTriggerPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/trigger/click",
                                    &rightTriggerPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/left/input/grip/pose", &leftGripPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/grip/pose", &rightGripPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/left/input/thumbstick/click", &runClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/a/click", &viewClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/x/click", &bookClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/b/click", &kiClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/y/click", &kiPictureClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/menu/click", &optionsClickPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/left/input/aim/pose", &leftAimPath);
        if (XR_SUCCEEDED(result))
            result = xrStringToPath(fInstance, "/user/hand/right/input/aim/pose", &rightAimPath);
        if (XR_FAILED(result)) {
            LogXrFailure("xrStringToPath(binding)", result);
            return false;
        }

        const XrActionSuggestedBinding bindings[] = {
            { fLeftStickAction, leftStickPath },
            { fRightStickAction, rightStickPath },
            { fTriggerClickAction, leftTriggerPath },
            { fTriggerClickAction, rightTriggerPath },
            { fGripAction, leftGripPath },
            { fGripAction, rightGripPath },
            { fRunClickAction, runClickPath },
            { fToggleViewAction, viewClickPath },
            { fOpenBookAction, bookClickPath },
            { fToggleKIAction, kiClickPath },
            { fTakeKIPictureAction, kiPictureClickPath },
            { fOpenOptionsAction, optionsClickPath },
            { fAimAction, leftAimPath },
            { fAimAction, rightAimPath },
        };
        XrInteractionProfileSuggestedBinding suggestion{
            XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING
        };
        suggestion.interactionProfile = profilePath;
        suggestion.countSuggestedBindings = static_cast<uint32_t>(std::size(bindings));
        suggestion.suggestedBindings = bindings;
        result = xrSuggestInteractionProfileBindings(fInstance, &suggestion);
        if (XR_FAILED(result)) {
            LogXrFailure("xrSuggestInteractionProfileBindings(Steam Frame)", result);
            return false;
        }

        XrSessionActionSetsAttachInfo attachInfo{ XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO };
        attachInfo.countActionSets = 1;
        attachInfo.actionSets = &fActionSet;
        result = xrAttachSessionActionSets(fSession, &attachInfo);
        if (XR_FAILED(result)) {
            LogXrFailure("xrAttachSessionActionSets", result);
            return false;
        }
        return true;
    }

    bool CreateSpacesAndSwapchain()
    {
        XrReferenceSpaceCreateInfo spaceInfo{ XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
        spaceInfo.poseInReferenceSpace.orientation.w = 1.f;
        XrResult result = xrCreateReferenceSpace(fSession, &spaceInfo, &fLocalSpace);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateReferenceSpace(LOCAL)", result);
            return false;
        }

        spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        result = xrCreateReferenceSpace(fSession, &spaceInfo, &fHeadSpace);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateReferenceSpace(VIEW)", result);
            return false;
        }

        for (size_t hand = 0; hand < fGripSpaces.size(); ++hand) {
            XrActionSpaceCreateInfo gripSpaceInfo{ XR_TYPE_ACTION_SPACE_CREATE_INFO };
            gripSpaceInfo.action = fGripAction;
            gripSpaceInfo.subactionPath = fHandPaths[hand];
            gripSpaceInfo.poseInActionSpace.orientation.w = 1.f;
            result = xrCreateActionSpace(fSession, &gripSpaceInfo, &fGripSpaces[hand]);
            if (XR_FAILED(result)) {
                LogXrFailure("xrCreateActionSpace(grip)", result);
                return false;
            }
        }

        for (size_t hand = 0; hand < fAimSpaces.size(); ++hand) {
            XrActionSpaceCreateInfo aimSpaceInfo{ XR_TYPE_ACTION_SPACE_CREATE_INFO };
            aimSpaceInfo.action = fAimAction;
            aimSpaceInfo.subactionPath = fHandPaths[hand];
            aimSpaceInfo.poseInActionSpace.orientation.w = 1.f;
            result = xrCreateActionSpace(fSession, &aimSpaceInfo, &fAimSpaces[hand]);
            if (XR_FAILED(result)) {
                LogXrFailure("xrCreateActionSpace(aim)", result);
                return false;
            }
        }

        uint32_t viewCount = 0;
        result = xrEnumerateViewConfigurationViews(fInstance, fSystemId, fViewType,
                                                   0, &viewCount, nullptr);
        if (XR_FAILED(result) || viewCount == 0) {
            LogXrFailure("xrEnumerateViewConfigurationViews(count)", result);
            return false;
        }
        if (viewCount != 2) {
            hsStatusMessageF("OpenXR stereo: primary stereo configuration reported {} views.", viewCount);
            return false;
        }
        fViewConfig.assign(viewCount,
            XrViewConfigurationView{ XR_TYPE_VIEW_CONFIGURATION_VIEW });
        result = xrEnumerateViewConfigurationViews(fInstance, fSystemId, fViewType,
                                                   viewCount, &viewCount, fViewConfig.data());
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateViewConfigurationViews(list)", result);
            return false;
        }

        uint32_t formatCount = 0;
        result = xrEnumerateSwapchainFormats(fSession, 0, &formatCount, nullptr);
        if (XR_FAILED(result) || formatCount == 0) {
            LogXrFailure("xrEnumerateSwapchainFormats(count)", result);
            return false;
        }
        std::vector<int64_t> formats(formatCount);
        result = xrEnumerateSwapchainFormats(fSession, formatCount, &formatCount, formats.data());
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateSwapchainFormats(list)", result);
            return false;
        }
        // Plasma's legacy materials blend in the authored, gamma-encoded color space.
        // Render through a UNORM view and describe those bytes as sRGB to OpenXR.
        const auto supports = [&formats](DXGI_FORMAT format) {
            return std::find(formats.begin(), formats.end(), format) != formats.end();
        };
        const bool rgbaSrgb = supports(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        const bool bgraSrgb = !rgbaSrgb && supports(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
        const bool legacyColor = rgbaSrgb || bgraSrgb;
        const auto format = rgbaSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB :
                            bgraSrgb ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB :
                            supports(DXGI_FORMAT_R8G8B8A8_UNORM) ? DXGI_FORMAT_R8G8B8A8_UNORM :
                            static_cast<DXGI_FORMAT>(formats.front());
        const auto viewFormat = rgbaSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM :
                                bgraSrgb ? DXGI_FORMAT_B8G8R8A8_UNORM : format;

        XrSwapchainCreateInfo swapchainInfo{ XR_TYPE_SWAPCHAIN_CREATE_INFO };
        swapchainInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        swapchainInfo.format = format;
        swapchainInfo.sampleCount = 1;
        for (const auto& view : fViewConfig) {
            swapchainInfo.width = std::max(swapchainInfo.width, view.recommendedImageRectWidth);
            swapchainInfo.height = std::max(swapchainInfo.height, view.recommendedImageRectHeight);
        }
        swapchainInfo.faceCount = 1;
        swapchainInfo.arraySize = viewCount;
        swapchainInfo.mipCount = 1;
        result = xrCreateSwapchain(fSession, &swapchainInfo, &fSwapchain);
        if (XR_FAILED(result)) {
            LogXrFailure("xrCreateSwapchain", result);
            return false;
        }

        uint32_t imageCount = 0;
        result = xrEnumerateSwapchainImages(fSwapchain, 0, &imageCount, nullptr);
        if (XR_FAILED(result) || imageCount == 0) {
            LogXrFailure("xrEnumerateSwapchainImages(count)", result);
            return false;
        }
        fSwapchainImages.assign(imageCount,
            XrSwapchainImageD3D11KHR{ XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR });
        result = xrEnumerateSwapchainImages(fSwapchain, imageCount, &imageCount,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(fSwapchainImages.data()));
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateSwapchainImages(list)", result);
            return false;
        }

        fRenderTargets.resize(imageCount * viewCount);
        for (uint32_t image = 0; image < imageCount; ++image) {
            for (uint32_t view = 0; view < viewCount; ++view) {
                D3D11_RENDER_TARGET_VIEW_DESC desc{};
                desc.Format = viewFormat;
                desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
                desc.Texture2DArray.MipSlice = 0;
                desc.Texture2DArray.FirstArraySlice = view;
                desc.Texture2DArray.ArraySize = 1;
                HRESULT hr = fDevice->CreateRenderTargetView(
                    fSwapchainImages[image].texture, &desc,
                    &fRenderTargets[image * viewCount + view]);
                if (FAILED(hr)) {
                    hsStatusMessageF("OpenXR movement: CreateRenderTargetView failed ({}).", hr);
                    return false;
                }
            }
        }

        const char* stereoSetting = std::getenv("PLASMA_OPENXR_RENDER");
        if (stereoSetting && std::strcmp(stereoSetting, "1") == 0) {
            auto stereo = std::make_unique<plDX11Pipeline>();
            if (stereo->Initialize(fDevice.Get(), fContext.Get(), swapchainInfo.width, swapchainInfo.height, legacyColor)) {
                const auto& graphics = plPipeline::fInitialPipeParams;
                stereo->SetGraphicsQuality(graphics.AntiAliasingAmount, graphics.AnisotropicLevel);
                fStereo = std::move(stereo);
                hsStatusMessageF("OpenXR stereo: native D3D11 scene pipeline initialized, swapchain {} via view {}.",
                                 static_cast<int>(format), static_cast<int>(viewFormat));
            } else {
                hsStatusMessage("OpenXR stereo: scene pipeline initialization failed. Using diagnostic eye colors.");
            }
        }

        uint32_t blendModeCount = 0;
        result = xrEnumerateEnvironmentBlendModes(fInstance, fSystemId, fViewType,
                                                  0, &blendModeCount, nullptr);
        if (XR_FAILED(result) || blendModeCount == 0) {
            LogXrFailure("xrEnumerateEnvironmentBlendModes(count)", result);
            return false;
        }
        std::vector<XrEnvironmentBlendMode> blendModes(blendModeCount);
        result = xrEnumerateEnvironmentBlendModes(fInstance, fSystemId, fViewType,
            blendModeCount, &blendModeCount, blendModes.data());
        if (XR_FAILED(result)) {
            LogXrFailure("xrEnumerateEnvironmentBlendModes(list)", result);
            return false;
        }
        if (std::find(blendModes.begin(), blendModes.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE)
            == blendModes.end())
            fBlendMode = blendModes.front();
        return true;
    }

    void SetControl(ControlEventCode code, bool active, bool& currentState)
    {
        if (currentState == active)
            return;
        plAvatarInputInterface* input = plAvatarInputInterface::GetInstance();
        if (input == nullptr)
            return;
        if (input->SetExternalControlState(code, active)) {
            currentState = active;
            hsStatusMessageF("OpenXR movement: control {} {}.", static_cast<int>(code),
                             active ? "pressed" : "released");
        }
    }

    std::optional<bool> ReadButton(XrAction action, XrPath hand) const
    {
        XrActionStateGetInfo info{ XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = action;
        info.subactionPath = hand;
        XrActionStateBoolean state{ XR_TYPE_ACTION_STATE_BOOLEAN };
        if (XR_FAILED(xrGetActionStateBoolean(fSession, &info, &state)) || !state.isActive)
            return std::nullopt;
        return state.currentState == XR_TRUE;
    }

    enum class PointerMode { None, World, FixedWorld, Screen };

    static pfGUIDialogMod* GetPresentedDialog(pfGUIDialogMod::Presentation presentation)
    {
        auto* gui = pfGameGUIMgr::GetInstance();
        if (!gui)
            return nullptr;
        for (auto* dialog = gui->GetActiveDialogs(); dialog; dialog = dialog->GetNext()) {
            if (dialog->GetPresentation() == presentation)
                return dialog;
        }
        return nullptr;
    }

    static pfGUIDialogMod* GetWorldPanelDialog()
    {
        return GetPresentedDialog(pfGUIDialogMod::Presentation::World);
    }

    static bool HasModalMenu()
    {
        auto* gui = pfGameGUIMgr::GetInstance();
        return gui && gui->IsModalBlocking();
    }

    pfGUIDialogMod* GetPuzzleDialog() const
    {
        return fStereo ? GetPresentedDialog(pfGUIDialogMod::Presentation::Camera) : nullptr;
    }

    bool UsesAuthoredSceneView() const
    {
        return GetPuzzleDialog() || GetWorldPanelDialog();
    }

    bool HasBlockingMenu() const
    {
        return cyMisc::fVRSettings.fPanelOpen || HasModalMenu() || UsesAuthoredSceneView() ||
            GetPresentedDialog(pfGUIDialogMod::Presentation::Anchored) ||
            GetPresentedDialog(pfGUIDialogMod::Presentation::AvatarPanel);
    }

    bool UsesAnchoredMenu() const
    {
        return HasBlockingMenu() || GetPresentedDialog(pfGUIDialogMod::Presentation::IndependentPanel);
    }

    pfGUIDialogMod* GetStandalonePanel() const
    {
        return HasBlockingMenu() ? nullptr : GetPresentedDialog(pfGUIDialogMod::Presentation::IndependentPanel);
    }

    void HandleKIMessage(const pfKIMsg& message)
    {
        if (message.GetCommand() == pfKIMsg::kGZInRange) {
            fNearbyMarker = message.GetSender();
            fNearbyMarkerNumber = message.GetIntValue();
        } else if (message.GetCommand() == pfKIMsg::kGZOutRange) {
            fNearbyMarker = nullptr;
        } else if (message.GetCommand() == pfKIMsg::kVRCaptureGZMarker &&
                   fNearbyMarkerNumber > 0 && message.GetIntValue() == -fNearbyMarkerNumber) {
            fNearbyMarker = nullptr;
            fAimCanSelect = false;
            const auto sound = plKeyFinder::Instance().StupidSearch(
                "GUI", "KIMini", plAudioInterface::Index(), "cSfxGZMarkerPickup");
            if (sound && sound->ObjectIsLoaded()) {
                auto* play = new plSoundMsg;
                play->fIndex = 0;
                play->fTime = 0.f;
                play->SetCmd(plSoundMsg::kGoToTime);
                play->SetCmd(plSoundMsg::kPlay);
                play->Send(sound);
            }
        }
    }

    static bool IsMiniKIPanel(const pfGUIDialogMod& panel)
    {
        return panel.GetName().compare_i("KIMini") == 0;
    }

    static hsBounds3 StandalonePanelBounds(const pfGUIDialogMod& panel)
    {
        hsBounds3 bounds;
        bounds.MakeEmpty();
        const bool miniKI = IsMiniKIPanel(panel);
        for (size_t i = 0; i < panel.GetNumControls(); ++i) {
            auto* control = panel.GetControl(i);
            if (control && control->IsVisible() && !control->HasFlag(pfGUIControlMod::kIntangible) &&
                !(miniKI && pfGUIDragBarCtrl::ConvertNoRef(control)))
                bounds.Union(&control->GetBounds());
        }
        return bounds;
    }

    static constexpr float kPanelSafeMin = .23f;
    static float StandalonePanelScale(const pfGUIDialogMod& panel)
    {
        return IsMiniKIPanel(panel) ? .75f * (cyMisc::fVRSettings.fMiniKISizePercent / 100.f) : 1.f;
    }

    static float PanelSafeMargin(float size)
    {
        // Wide layouts need more travel.
        if (size <= 1.f - 2.f * kPanelSafeMin)
            return kPanelSafeMin;
        return std::max(.03f, (.94f - size) * .5f);
    }

    hsVector3 StandalonePanelOffset(const hsBounds3& bounds, float scale,
                                   const pfGUIDialogMod& panel) const
    {
        if (bounds.GetType() != kBoundsNormal)
            return hsVector3(0.f, 0.f, 0.f);

        const auto& low = bounds.GetMins();
        const auto& high = bounds.GetMaxs();
        const bool miniKI = IsMiniKIPanel(panel);
        const auto& saved = miniKI ? fMiniKIOffset : fJalakPanelOffset;
        constexpr uint32_t kMiniKIDragBarTag = 50; // xKIConstants.kGUI.miniDragBar
        auto* bar = miniKI ? panel.GetControlFromTag(kMiniKIDragBarTag) : nullptr;
        const auto grab = bar ? bar->GetBounds().GetCenter() : bounds.GetCenter();
        auto visible = fPanelViewBounds.value_or(std::array{ .05f, .95f, .05f, .95f });
        for (float& edge : visible)
            edge = .5f + (edge - .5f) / scale;
        const auto place = [&](int axis) {
            const float first = visible[axis * 2];
            const float last = visible[axis * 2 + 1];
            const float minimum = first - low[axis];
            const float maximum = last - high[axis];
            float offset = saved ? (*saved)[axis] : 0.f;
            if (!miniKI && !saved) {
                // Keep the original, comfortably centered starting position.
                const float margin = PanelSafeMargin(high[axis] - low[axis]);
                const float startMin = margin - low[axis];
                const float startMax = 1.f - margin - high[axis];
                offset = startMin <= startMax ? std::clamp(0.f, startMin, startMax) : (startMin + startMax) * .5f;
            }
            if (!miniKI && minimum <= maximum)
                return std::clamp(offset, minimum, maximum);
            if (!saved)
                offset = minimum <= maximum ? std::clamp(offset, minimum, maximum) : (minimum + maximum) * .5f;
            // Keep the grab area reachable when the whole panel cannot fit, or
            // when moving the mini-KI's chat out of the way.
            return std::clamp(offset, first - grab[axis], last - grab[axis]);
        };
        return hsVector3(place(0), place(1), 0.f);
    }

    bool HasScreenCursor() const
    {
        return GetPointerMode() == PointerMode::Screen && (cyMisc::fVRSettings.fPanelOpen ||
            !plMouseDevice::GetHideCursor() || GetPuzzleDialog() ||
            GetPresentedDialog(pfGUIDialogMod::Presentation::Anchored) ||
            GetPresentedDialog(pfGUIDialogMod::Presentation::IndependentPanel) ||
            GetPresentedDialog(pfGUIDialogMod::Presentation::AvatarPanel));
    }

    static const plTransitionMgr* GetTransitionMgr()
    {
        const auto* client = plClient::GetInstance();
        return client ? client->GetTransitionMgr() : nullptr;
    }

    bool IsLinkTransition() const
    {
        const auto* transition = GetTransitionMgr();
        return plNetLinkingMgr::GetInstance()->Linking() ||
            (fLocalAvatar && fLocalAvatar->IsMidLink()) ||
            (transition && transition->IsLinkFadeActive());
    }

    pfGUIDialogMod* GetNexusPointerDialog() const
    {
        return !cyMisc::fVRSettings.fPanelOpen && !fNexusSurface.empty() && !HasModalMenu()
            ? GetWorldPanelDialog() : nullptr;
    }

    bool IsSwimming() const
    {
        auto* brain = fLocalAvatar ? plAvBrainSwim::ConvertNoRef(fLocalAvatar->GetCurrentBrain()) : nullptr;
        return brain && brain->IsSwimming();
    }

    bool ShouldFollowAvatarAnimation() const
    {
        if (!fStereo || !fWantsFirstPerson || !fLocalAvatar || IsLinkTransition() ||
            UsesAuthoredSceneView())
            return false;
        const auto* brain = fLocalAvatar->GetCurrentBrain();
        return IsSwimming() || fLocalAvatar->IsAttachedToObject() || (brain && brain->IsRunningTask());
    }

    plAvBrainGeneric* GetChairBrain() const
    {
        if (!fStereo || !fLocalAvatar || IsLinkTransition())
            return nullptr;
        auto* brain = plAvBrainGeneric::ConvertNoRef(fLocalAvatar->GetCurrentBrain());
        return brain && brain->GetType() == plAvBrainGeneric::kSit ? brain : nullptr;
    }

    bool CanAimWhileSeated() const
    {
        auto* brain = GetChairBrain();
        if (!brain || brain->GetMode() != plAvBrainGeneric::kNormal)
            return false;
        auto* stage = brain->GetCurStage();
        return stage && stage->GetAdvanceType() == plAnimStage::kAdvanceOnMove;
    }

    bool ShouldKeepAvatarView(plVirtualCam1& camera) const
    {
        // A script can request third person without supplying a camera.
        // Actual puzzle and inspection cameras still provide their own view.
        return fStereo && fWantsFirstPerson && !camera.HasScriptedCameraOverride() && !camera.HasVRAuthoredView() &&
            (camera.HasFlags(plVirtualCam1::kScriptsForced3rd) || camera.HasFlags(plVirtualCam1::kScriptsDisabled1st)) &&
            !HasBlockingMenu() && !IsLinkTransition();
    }

    const hsMatrix44* GetTrackingOrigin() const
    {
        const auto* camera = plVirtualCam1::Instance();
        if (camera && camera->HasVRAuthoredView())
            return nullptr;
        if (fAnimatedTrackingOrigin)
            return &*fAnimatedTrackingOrigin;
        return camera && camera->GetFirstPersonTrackingOrigin() ? &*camera->GetFirstPersonTrackingOrigin() : nullptr;
    }

    PointerMode GetPointerMode() const
    {
        if (UsesAnchoredMenu())
            return PointerMode::Screen;
        auto* camera = plVirtualCam1::Instance();
        if (fStereo && camera && camera->HasVRAuthoredView())
            return PointerMode::FixedWorld;
        if (CanAimWhileSeated()) {
            if (!GetTrackingOrigin() || !fWantsFirstPerson ||
                (camera && camera->HasScriptedCameraOverride()))
                return PointerMode::FixedWorld;
            return PointerMode::World;
        }
        if (ShouldFollowAvatarAnimation())
            return PointerMode::None;
        if (camera) {
            if (fStereo && (camera->Is1stPersonCamera() || ShouldKeepAvatarView(*camera)))
                return PointerMode::World;
            if (camera->HasScriptedCamera())
                return fStereo ? PointerMode::FixedWorld : PointerMode::Screen;
            if (camera->Is1stPersonCamera())
                return PointerMode::World;
        }
        return PointerMode::None;
    }

    void SampleViewButton(plAvatarInputInterface& input)
    {
        const auto viewClick = ReadButton(fToggleViewAction, fHandPaths[1]);
        const bool toggle = viewClick == true && fViewClick == false;
        fViewClick = viewClick;
        if (fInitialViewSelected && !toggle)
            return;

        auto* camera = plVirtualCam1::Instance();
        const auto* net = plNetClientApp::GetInstance();
        if (!net || !net->GetFlagsBit(plNetClientApp::kPlayingGame) ||
            fLocalAvatar->IsMidLink() || fLocalAvatar->IsInputSuspended() ||
            !camera || !camera->GetCurrentStackCamera() || !camera->HasFlags(plVirtualCam1::kRender) ||
            !camera->HasFlags(plVirtualCam1::kFirstPersonEnabled) || camera->HasScriptedCamera() ||
            HasBlockingMenu())
            return;

        if (toggle || !camera->Is1stPersonCamera()) {
            const bool firstPerson = !camera->Is1stPersonCamera();
            if (!input.SetExternalControlState(S_SET_FIRST_PERSON_MODE, true))
                return;
            input.SetExternalControlState(S_SET_FIRST_PERSON_MODE, false);
            fWantsFirstPerson = firstPerson;
            hsStatusMessage(toggle ? "OpenXR view: A pressed, requested camera toggle."
                                   : "OpenXR view: requested first person at startup.");
        }
        fInitialViewSelected = true;
    }

    void CloseSettingsPanel(bool back)
    {
        fSettingsPanel.Close();
        cyMisc::fVRSettings.fPanelOpen = false;
        fSettingsCursor.reset();
        if (back) {
            if (auto* gui = pfGameGUIMgr::GetInstance())
                gui->ShowDialog("OptionsMenuGUI");
        }
    }

    void SampleMenuButtons()
    {
        const auto bookClick = ReadButton(fOpenBookAction, fHandPaths[1]);
        const auto optionsClick = ReadButton(fOpenOptionsAction, fHandPaths[1]);
        const auto kiClick = ReadButton(fToggleKIAction, fHandPaths[1]);
        const auto pictureClick = ReadButton(fTakeKIPictureAction, fHandPaths[1]);
        const bool openBook = bookClick == true && fBookClick == false;
        const bool openOptions = optionsClick == true && fOptionsClick == false;
        const bool toggleKI = kiClick == true && fKIClick == false;
        const bool takePicture = pictureClick == true && fKIPictureClick == false;
        fBookClick = bookClick;
        fOptionsClick = optionsClick;
        fKIClick = kiClick;
        fKIPictureClick = pictureClick;
        if (!openBook && !openOptions && !toggleKI && !takePicture)
            return;

        const auto* net = plNetClientApp::GetInstance();
        if (!net || !net->GetFlagsBit(plNetClientApp::kPlayingGame) || fLocalAvatar->IsMidLink())
            return;

        if (cyMisc::fVRSettings.fPanelOpen) {
            if (openOptions)
                CloseSettingsPanel(true);
            return;
        }
        if (openOptions) {
            hsStatusMessage("OpenXR interaction: requested the options menu.");
            (new pfKIMsg(pfKIMsg::kKIShowOptionsMenu))->Send();
        } else if (toggleKI && (!HasBlockingMenu() ||
                   (!HasModalMenu() && GetPresentedDialog(pfGUIDialogMod::Presentation::AvatarPanel)))) {
            auto* request = new pfKIMsg(pfKIMsg::kMiniBigKIToggle);
            request->SetIntValue(1); // Open the full KI directly.
            request->Send();
            hsStatusMessage("OpenXR interaction: requested the full KI toggle.");
        } else if (takePicture && !HasBlockingMenu()) {
            (new pfKIMsg(pfKIMsg::kKITakePicture))->Send();
            hsStatusMessage("OpenXR interaction: requested a KI picture.");
        } else if (openBook && !HasBlockingMenu()) {
            hsStatusMessage("OpenXR interaction: requested the Relto book.");
            (new pfKIMsg(pfKIMsg::kKIOpenYeehsaBook))->Send();
        }
    }

    bool SampleButtons(plAvatarInputInterface* input)
    {
        SampleViewButton(*input);
        SampleMenuButtons();
        const size_t hand = cyMisc::fVRSettings.fLeftHandPointer ? 0 : 1;
        if (hand != fPointerHand) {
            ClearScreenPointer();
            if (auto* scene = plSceneInputInterface::GetInstance())
                scene->ClearControllerAim();
            fPointerHand = hand;
            fPointerTrigger.reset();
            fPointerTriggerJumps = false;
        }
        const auto pointerTrigger = ReadButton(fTriggerClickAction, fHandPaths[fPointerHand]);
        const bool pointerPressed = pointerTrigger == true && fPointerTrigger == false;
        fPointerTrigger = pointerTrigger;
        if (pointerTrigger != true)
            fPointerTriggerJumps = false;
        else if (pointerPressed) {
            fPointerTriggerJumps = GetPointerMode() == PointerMode::None;
            fSelectPressed = !fPointerTriggerJumps;
        }

        const auto runClick = ReadButton(fRunClickAction, fHandPaths[0]);
        const bool toggleRun = runClick == true && fRunClick == false;
        fRunClick = runClick;
        if (toggleRun && !cyMisc::fVRSettings.fPanelOpen) {
            plNetClientApp* net = plNetClientApp::GetInstance();
            pfGameGUIMgr* gui = pfGameGUIMgr::GetInstance();
            if (net && net->GetFlagsBit(plNetClientApp::kPlayingGame) && (!gui || !gui->IsModalBlocking())) {
                const bool run = !fLocalAvatar->GetInputFlag(B_CONTROL_ALWAYS_RUN);
                input->ForceAlwaysRun(run);
                hsStatusMessageF("OpenXR interaction: {} mode.", run ? "run" : "walk");
            }
        }
        return ReadButton(fTriggerClickAction, fHandPaths[1 - fPointerHand]) == true || fPointerTriggerJumps;
    }

    bool ApplyActions(float seconds = 0.f)
    {
        plAvatarInputInterface* input = plAvatarInputInterface::GetInstance();
        if (input == nullptr)
            return false;

        plAvatarMgr* avatarManager = plAvatarMgr::GetInstance();
        plArmatureMod* localAvatar = avatarManager != nullptr
            ? avatarManager->GetLocalAvatar()
            : nullptr;
        if (localAvatar != fLocalAvatar) {
            if (cyMisc::fVRSettings.fPanelOpen)
                CloseSettingsPanel(false);
            ReleaseControls();
            fLocalAvatar = localAvatar;
            ResetTrackingCenter();
            ResetHandPoses();
            ResetAnimatedView();
            fHeadToEye.reset();
            fBodyToEye.reset();
        }
        if (localAvatar == nullptr || !fSessionRunning || !fFocused) {
            ReleaseControls();
            return false;
        }

        XrVector2f left{ 0.f, 0.f };
        XrVector2f right{ 0.f, 0.f };
        bool jump = false;
        bool moveStickActive = false;
        bool turnStickActive = false;
        XrActiveActionSet activeSet{ fActionSet, XR_NULL_PATH };
        XrActionsSyncInfo syncInfo{ XR_TYPE_ACTIONS_SYNC_INFO };
        syncInfo.countActiveActionSets = 1;
        syncInfo.activeActionSets = &activeSet;
        XrResult result = xrSyncActions(fSession, &syncInfo);
        const bool actionsSynced = result == XR_SUCCESS;
        if (actionsSynced) {
            XrActionStateGetInfo getInfo{ XR_TYPE_ACTION_STATE_GET_INFO };
            XrActionStateVector2f vectorState{ XR_TYPE_ACTION_STATE_VECTOR2F };

            getInfo.action = fLeftStickAction;
            getInfo.subactionPath = fHandPaths[0];
            result = xrGetActionStateVector2f(fSession, &getInfo, &vectorState);
            if (XR_SUCCEEDED(result) && vectorState.isActive) {
                left = vectorState.currentState;
                moveStickActive = true;
            }

            getInfo.action = fRightStickAction;
            getInfo.subactionPath = fHandPaths[1];
            vectorState = { XR_TYPE_ACTION_STATE_VECTOR2F };
            result = xrGetActionStateVector2f(fSession, &getInfo, &vectorState);
            if (XR_SUCCEEDED(result) && vectorState.isActive) {
                right = vectorState.currentState;
                turnStickActive = true;
            }
            jump = SampleButtons(input);
        } else {
            ReleaseControls();
            return false;
        }

        if (cyMisc::fVRSettings.fPanelOpen) {
            left = {};
            right = {};
            jump = false;
        }
        auto* camera = plVirtualCam1::Instance();
        auto* brain = fLocalAvatar->GetCurrentBrain();
        auto* controller = fLocalAvatar->GetController();
        const auto& settings = cyMisc::fVRSettings;
        // Keep ordinary controls for climbing and scripted avatar activities.
        const bool teleportMode = fStereo && fWantsFirstPerson && settings.fTeleportMovement &&
            (plAvBrainHuman::ConvertNoRef(brain) || plAvBrainSwim::ConvertNoRef(brain));
        fTeleportStick.reset();
        if (teleportMode && moveStickActive && !settings.fPanelOpen)
            fTeleportStick = left;
        SetControl(B_CONTROL_MOVE_FORWARD, !teleportMode && left.y > kMovementDeadzone, fForward);
        SetControl(B_CONTROL_MOVE_BACKWARD, !teleportMode && left.y < -kMovementDeadzone, fBackward);
        SetControl(B_CONTROL_STRAFE_LEFT, !teleportMode && left.x < -kMovementDeadzone, fStrafeLeft);
        SetControl(B_CONTROL_STRAFE_RIGHT, !teleportMode && left.x > kMovementDeadzone, fStrafeRight);
        // The mini-KI and Jalak panels can stay open during normal movement.
        const bool movementBlocked = HasBlockingMenu();
        const bool linking = IsLinkTransition();
        const bool canUseViewExit = fStereo && !movementBlocked && !linking;
        const bool scriptedView = canUseViewExit && camera && camera->HasScriptedCamera() &&
            fLocalAvatar->IsInputSuspended() && !fLocalAvatar->IsAttachedToObject();
        const auto stickPressed = [](bool active, float deflection, float threshold, bool& armed) {
            if (!active || deflection <= kMovementDeadzone) {
                armed = active;
                return false;
            }
            return deflection > threshold && std::exchange(armed, false);
        };
        const float stick = std::abs(right.x);
        const bool movePressed = stickPressed(canUseViewExit && teleportMode && moveStickActive,
                                              std::hypot(left.x, left.y), .60f, fExitMoveStickArmed);
        const bool turnPressed = stickPressed(canUseViewExit && turnStickActive, stick,
                                              kTurnPressThreshold, fExitTurnStickArmed);
        // The bookshelf listens for the normal Exit Mode control while its
        // script has suspended avatar movement.
        const bool exitScriptedView = scriptedView && (movePressed || turnPressed);
        SetControl(B_CONTROL_EXIT_MODE, exitScriptedView, fExitViewControl);
        if (exitScriptedView && fExitViewControl) {
            CancelTeleport();
            fTurnAfterViewExit = turnPressed;
        }
        if (!canUseViewExit || !turnStickActive || stick <= kMovementDeadzone)
            fTurnAfterViewExit = false;
        const bool freeTurn = fStereo && camera && controller && !camera->HasScriptedCameraOverride() &&
            !camera->HasVRAuthoredView() &&
            (plAvBrainHuman::ConvertNoRef(brain) || IsSwimming()) &&
            !brain->IsRunningTask() && !movementBlocked && !linking &&
            !fLocalAvatar->IsInputSuspended() && !fLocalAvatar->IsAttachedToObject();
        const bool legacyTurn = !fStereo ||
            (!freeTurn && !settings.fSnapTurning && !movementBlocked && !fTurnAfterViewExit);
        SetControl(B_CONTROL_ROTATE_LEFT, legacyTurn && right.x < -kMovementDeadzone, fTurnLeft);
        SetControl(B_CONTROL_ROTATE_RIGHT, legacyTurn && right.x > kMovementDeadzone, fTurnRight);
        float turnMotion = 0.f;
        // Carry a held turn through the bookshelf's asynchronous exit so a
        // snap turn does not require a second push.
        if (freeTurn && std::exchange(fTurnAfterViewExit, false))
            fSnapTurnArmed = true;
        if (!turnStickActive || !freeTurn)
            fSnapTurnArmed = false;
        else if (stick < kMovementDeadzone)
            fSnapTurnArmed = true;
        else if (settings.fSnapTurning && fSnapTurnArmed && stick > kTurnPressThreshold) {
            const float turn = std::copysign(settings.fSnapDegrees * kRadiansPerDegree, -right.x);
            if (controller->ApplyHeadingDelta(turn)) {
                fSnapTurnArmed = false;
                turnMotion = 1.f;
            }
        } else if (!settings.fSnapTurning && seconds > 0.f) {
            const float amount = (stick - kMovementDeadzone) / (1.f - kMovementDeadzone);
            const float turn = std::copysign(settings.fSmoothDegreesPerSecond * kRadiansPerDegree * amount * seconds, -right.x);
            if (controller->ApplyHeadingDelta(turn))
                turnMotion = amount;
        }
        if (settings.fMotionVignette) {
            const bool canMove = !movementBlocked && !IsLinkTransition() &&
                !fLocalAvatar->IsInputSuspended() && !fLocalAvatar->IsAttachedToObject();
            const float movement = canMove && (fForward || fBackward || fStrafeLeft || fStrafeRight) ? .7f : 0.f;
            const float target = std::max(movement, turnMotion);
            if (settings.fSnapTurning && turnMotion > 0.f)
                fMotionVignette = 1.f;
            else
                fMotionVignette += (target - fMotionVignette) * (1.f - std::exp(-seconds / .12f));
        } else {
            fMotionVignette = 0.f;
        }
        SetControl(B_CONTROL_JUMP, jump, fJump);
        return actionsSynced;
    }

    bool LocateTrackedPose(XrSpace space, XrSpace base, XrTime time, XrPosef& pose) const
    {
        XrSpaceLocation location{ XR_TYPE_SPACE_LOCATION };
        const XrResult result = xrLocateSpace(space, base, time, &location);
        if (XR_FAILED(result) || (location.locationFlags & kTrackedPose) != kTrackedPose)
            return false;
        pose = location.pose;
        return true;
    }

    bool LocateActionPose(XrAction action, XrPath hand, XrSpace space, XrSpace base, XrTime time,
                          XrPosef& pose) const
    {
        XrActionStateGetInfo info{ XR_TYPE_ACTION_STATE_GET_INFO };
        info.action = action;
        info.subactionPath = hand;
        XrActionStatePose state{ XR_TYPE_ACTION_STATE_POSE };
        return XR_SUCCEEDED(xrGetActionStatePose(fSession, &info, &state)) && state.isActive &&
            LocateTrackedPose(space, base, time, pose);
    }

    std::optional<hsMatrix44> SampleActionPose(XrAction action, XrPath hand, XrSpace space, XrTime time) const
    {
        XrPosef pose;
        if (LocateActionPose(action, hand, space, fLocalSpace, time, pose))
            return TrackingTransform(pose);
        return std::nullopt;
    }

    hsMatrix44 TrackingTransform(const XrPosef& pose) const
    {
        hsMatrix44 transform;
        CameraRotation(pose.orientation).MakeMatrix(&transform);
        transform = fTrackingYawInverse * transform;
        const hsVector3 offset = CameraPosition(pose.position) - *fTrackingCenter + fRoomScaleViewOffset;
        hsVector3 position = fTrackingYawInverse * offset;
        position.fY += fStereo ? cyMisc::fVRSettings.fSeatedHeightCm * (.01f * kPlasmaUnitsPerMeter) : 0.f;
        transform.SetTranslate(&position);
        return transform;
    }

    void SteerAvatar(const XrPosef& head)
    {
        auto* currentBrain = fLocalAvatar->GetCurrentBrain();
        auto* swim = plAvBrainSwim::ConvertNoRef(currentBrain);
        auto* brain = plAvBrainHuman::ConvertNoRef(swim ? fLocalAvatar->GetNextBrain(swim) : currentBrain);
        auto* controller = fLocalAvatar->GetController();
        auto* gui = pfGameGUIMgr::GetInstance();
        if ((!brain && !swim) || !controller || (brain && brain->IsRunningTask()) || fLocalAvatar->IsAttachedToObject() ||
            fLocalAvatar->IsInputSuspended() ||
            fLocalAvatar->IsMidLink() || (gui && gui->IsModalBlocking()))
            return;

        hsMatrix44 rotation;
        CameraRotation(head.orientation).MakeMatrix(&rotation);
        const hsVector3 forward = fTrackingYawInverse * (rotation * hsVector3(0.f, 0.f, 1.f));
        if (forward.fX * forward.fX + forward.fZ * forward.fZ < 0.01f)
            return;
        const float heading = std::atan2(forward.fX, forward.fZ);
        // Camera +X is right. Positive rotation about the avatar's +Z turns left.
        if (std::abs(heading) < 0.002f || !controller->ApplyHeadingDelta(-heading))
            return;

        // This yaw now comes from the avatar camera's base transform. Remove
        // it from local tracking so the headset, hands, and pointer turn once.
        const hsVector3 up(0.f, 1.f, 0.f);
        hsMatrix44 compensation;
        hsQuat(-heading, &up).MakeMatrix(&compensation);
        fTrackingYawInverse = compensation * fTrackingYawInverse;
        if (!fLoggedHeadSteering) {
            hsStatusMessage("OpenXR tracking: headset yaw steered the avatar.");
            fLoggedHeadSteering = true;
        }
    }

    void SampleTracking(XrTime time, bool actionsSynced)
    {
        plVirtualCam1* camera = plVirtualCam1::Instance();
        plNetClientApp* net = plNetClientApp::GetInstance();
        if (!fLocalAvatar || !net || !net->GetFlagsBit(plNetClientApp::kPlayingGame) || !camera) {
            ResetTrackingCenter();
            return;
        }
        if (actionsSynced && (GetPointerMode() == PointerMode::FixedWorld || CanAimWhileSeated())) {
            XrPosef aim;
            fFixedAimTransform.reset();
            if (LocateActionPose(fAimAction, fHandPaths[fPointerHand], fAimSpaces[fPointerHand], fLocalSpace, time, aim))
                fFixedAimTransform = LocalPose(aim);
        }
        if (fStereo && camera->HasVRAuthoredView()) {
            ResetTrackingCenter();
            fHeadTransform.reset();
            return;
        }
        if (!camera->Is1stPersonCamera() && !ShouldFollowAvatarAnimation() &&
            !ShouldKeepAvatarView(*camera) && !fAnimatedTrackingOrigin) {
            ResetTrackingCenter();
            return;
        }
        if (!fFocused)
            return;

        XrPosef head;
        if (!LocateTrackedPose(fHeadSpace, fLocalSpace, time, head))
            return;

        if (!fTrackingCenter) {
            hsMatrix44 headRotation;
            CameraRotation(head.orientation).MakeMatrix(&headRotation);
            const hsVector3 heading = headRotation * hsVector3(0.f, 0.f, 1.f);
            if (heading.fX * heading.fX + heading.fZ * heading.fZ < 0.01f)
                return;
            const hsVector3 up(0.f, 1.f, 0.f);
            hsQuat(-std::atan2(heading.fX, heading.fZ), &up).MakeMatrix(&fTrackingYawInverse);
            fTrackingCenter = CameraPosition(head.position);
            fLastHeadingSample.reset();
            hsStatusMessage("OpenXR tracking: centered on the first-person camera.");
        }
        const bool swimming = fWantsFirstPerson && IsSwimming() && !camera->HasScriptedCameraOverride();
        const bool walking = !ShouldFollowAvatarAnimation() &&
            (ShouldKeepAvatarView(*camera) || (!fAnimatedTrackingOrigin && !camera->HasScriptedCamera()));
        if (actionsSynced && cyMisc::fVRSettings.fHeadSteering && (swimming || walking) &&
            !IsLinkTransition() && !HasBlockingMenu())
            SteerAvatar(head);
        fHeadTransform = TrackingTransform(head);

        if (!actionsSynced)
            return;

        fRoomScaleHead = CameraPosition(head.position);
        for (size_t hand = 0; hand < fGripSpaces.size(); ++hand)
            fGripTransforms[hand] = SampleActionPose(fGripAction, fHandPaths[hand], fGripSpaces[hand], time);
        fAimTransform = SampleActionPose(fAimAction, fHandPaths[fPointerHand], fAimSpaces[fPointerHand], time);
        if (fTeleportStick)
            fTeleportAim = fPointerHand == 0 ? fAimTransform
                : SampleActionPose(fAimAction, fHandPaths[0], fAimSpaces[0], time);
    }

    void ResetTrackingCenter()
    {
        fTrackingCenter.reset();
        fRoomScaleHead.reset();
        fLastRoomScaleHead.reset();
        fPendingRoomScaleStep.Set(0.f, 0.f, 0.f);
        fInterpolatingRoomScaleStep.Set(0.f, 0.f, 0.f);
        fRoomScaleViewOffset.Set(0.f, 0.f, 0.f);
        fSubmittedRoomScaleStep = false;
    }

    plPhysicalControllerCore* GetLocalController() const
    {
        auto* manager = plAvatarMgr::GetInstance();
        return fLocalAvatar && manager && manager->GetLocalAvatar() == fLocalAvatar
            ? fLocalAvatar->GetController() : nullptr;
    }

    void CancelTeleport()
    {
        fTeleportInput = TeleportInput::Inactive;
        fTeleportGuide.reset();
    }

    TeleportGuide TraceTeleportGuide(plPhysicalControllerCore& controller, const hsPoint3& origin,
                                     const hsVector3& forward, bool logFailure = false) const
    {
        constexpr int kSegments = 30;
        constexpr float kFlightTime = 1.25f;
        constexpr float kHalfGravity = 16.f;
        // At terminal speed the avatar falls beyond the timed panic link
        // threshold before reaching the end of this probe.
        constexpr float kDropDepth = 400.f;
        const float panicDepth = plPhysicalControllerCore::kGravityMagnitude *
            (plAvBrainHuman::kAirTimePanicThreshold - .5f);
        const bool canPanicLink = fLocalAvatar->CanPanicLink();
        const bool swimming = IsSwimming();
        hsPoint3 feet;
        controller.GetPositionSim(feet);
        TeleportGuide guide;
        guide.fAimDirection = forward;
        guide.fSubworld = controller.GetSubworld();
        guide.fArc.reserve(kSegments + 2);
        guide.fArc.push_back(origin);
        guide.fLadder = controller.FindTeleportLadder(origin, forward);
        if (guide.fLadder) {
            guide.fArc.push_back(guide.fLadder->fAimPoint);
            return guide;
        }
        const hsVector3 velocity(forward.fX * 36.f, forward.fY * 36.f, forward.fZ * 30.f + 7.f);
        for (int segment = 1; segment <= kSegments; ++segment) {
            const float t = kFlightTime * segment / kSegments;
            auto next = origin + velocity * t;
            next.fZ -= kHalfGravity * t * t;
            guide.fArc.push_back(next);
        }
        auto probeEnd = guide.fArc.back();
        probeEnd.fZ -= kDropDepth;
        guide.fArc.push_back(probeEnd);
        guide.fTransition = controller.TraceTeleportSubworld(guide.fArc, canPanicLink, logFailure);
        if (guide.fTransition) {
            guide.fDropDestination = guide.fTransition->fFallStart;
            return guide;
        }

        const auto trajectory = guide.fArc;
        guide.fArc.resize(1);
        const auto tryWater = [&](const plControllerHitRecord& hit) {
            guide.fSwim = controller.FindSwimTeleport(hit, true, swimming);
            if (guide.fSwim)
                guide.fArc.push_back(hit.Point);
            return guide.fSwim.has_value();
        };
        const auto waterAbove = [&](const hsPoint3& point) {
            const hsVector3 up(0.f, 0.f, 8.f);
            return controller.TraceTeleportWater(point + up, point);
        };
        // Missing geometry in an isolated simulation is not evidence of a
        // drop. Authored link regions can still opt in to falling teleports.
        const bool canDropIntoVoid = canPanicLink && !guide.fSubworld;
        const auto findLinkDrop = [&] {
            // The center ray can hit the far side of the shaft during its
            // descent. Check the portion of the arc inside the opening.
            for (size_t i = guide.fArc.size(); i > 1 && guide.fArc[i - 1].fZ < feet.fZ; --i) {
                if (auto drop = controller.FindTeleportDrop(guide.fArc[i - 1], kDropDepth, canPanicLink, true)) {
                    guide.fDropDestination = drop;
                    guide.fArc.resize(i);
                    return;
                }
            }
        };
        bool crossedWater = false;
        for (int segment = 1; segment <= kSegments + 1; ++segment) {
            const bool vertical = segment > kSegments;
            const auto& next = trajectory[segment];
            const auto& from = guide.fArc.back();
            auto hit = controller.TraceTeleportSegment(from, next);
            if (auto water = controller.TraceTeleportWater(from, hit ? hit->Point : next)) {
                crossedWater = true;
                if (tryWater(*water))
                    break;
            }
            if (hit) {
                if (swimming) {
                    if (const auto water = waterAbove(hit->Point); water && tryWater(*water))
                        break;
                    guide.fSwim = controller.FindSwimTeleport(*hit, false, true);
                    guide.fArc.push_back(guide.fSwim ? guide.fSwim->fMarker : hit->Point);
                    break;
                }
                guide.fArc.push_back(hit->Point);
                guide.fDestination = controller.FindTeleportDestination(*hit, origin);
                const bool aimedAtFloor = hit->Point.fZ >= feet.fZ - panicDepth &&
                    controller.IsTeleportSurfaceWalkable(*hit);
                guide.fSurface = std::move(hit);
                // An unreachable floor should stay red. Backtracking along
                // its arc can find a link volume over a different spot.
                if (!guide.fDestination && !aimedAtFloor && !crossedWater && !waterAbove(guide.fSurface->Point)) {
                    findLinkDrop();
                    if (!guide.fDropDestination && canDropIntoVoid && guide.fArc.back().fZ < feet.fZ - panicDepth)
                        guide.fDropDestination = controller.FindTeleportDrop(guide.fArc.back(), panicDepth, canPanicLink);
                }
                break;
            }
            if (vertical) {
                // A low hand can cast the entire arc below the surface.
                if (swimming) {
                    const auto sample = hsPoint3(from.fX, from.fY, feet.fZ - 1.f);
                    if (const auto water = waterAbove(sample); water && tryWater(*water))
                        break;
                    break;
                }
                if (!crossedWater) {
                    findLinkDrop();
                    if (!guide.fDropDestination && canDropIntoVoid)
                        guide.fDropDestination = controller.FindTeleportDrop(next, panicDepth, canPanicLink);
                }
                break;
            }
            guide.fArc.push_back(next);
        }
        return guide;
    }

    static const plCoordinateInterface* GetTeleportWorldCoords(const plKey& world)
    {
        const auto* object = world ? plSceneObject::ConvertNoRef(world->ObjectIsLoaded()) : nullptr;
        return object ? object->GetCoordinateInterface() : nullptr;
    }

    bool UpdateTeleport(plPhysicalControllerCore* controller, bool canWalk)
    {
        if (!canWalk || !fTeleportStick || fJump) {
            CancelTeleport();
            return false;
        }
        const auto stick = *fTeleportStick;
        const float deflection = std::hypot(stick.x, stick.y);
        if (fTeleportInput == TeleportInput::Inactive) {
            if (deflection <= kMovementDeadzone)
                fTeleportInput = TeleportInput::Ready;
            return false;
        }
        if (fTeleportInput == TeleportInput::Ready) {
            if (!fTeleportAim || stick.y < .60f)
                return false;
            fTeleportInput = TeleportInput::Aiming;
        }

        if (deflection > .45f)
            return false;

        fTeleportInput = TeleportInput::Ready;
        auto preview = std::exchange(fTeleportGuide, std::nullopt);
        if (!preview || preview->fSubworld != controller->GetSubworld())
            return false;
        auto origin = preview->fArc.front();
        auto aimDirection = preview->fAimDirection;
        const auto* subworld = controller->GetSubworldCI();
        if (preview->fAimInDestination) {
            const auto* destination = GetTeleportWorldCoords(preview->fTransition->fWorld);
            if (!destination)
                return false;
            // Recast toward the point shown on the deck, using its current
            // position. A world-space ray would slide across a rotating deck.
            auto aim = destination->GetLocalToWorld() * *preview->fAimInDestination;
            if (subworld)
                aim = subworld->GetWorldToLocal() * aim;
            const auto adjustedOrigin = aim.GetTranslate();
            if (controller->TraceTeleportSegment(origin, adjustedOrigin))
                return false;
            origin = adjustedOrigin;
            aimDirection = aim * hsVector3(0.f, 0.f, 1.f);
        } else if (subworld && preview->fTransition && !preview->fTransition->fWorld) {
            // Keep the displayed shot fixed against the main world while
            // the source platform moves between rendering and stick release.
            const auto previewToSim = subworld->GetWorldToLocal() * preview->fSimToWorld;
            origin = previewToSim * origin;
            aimDirection = previewToSim * aimDirection;
        }
        if (IsTeleportOriginObstructed(*controller, origin))
            return false;
        if (preview->fTransition) {
            const auto confirmed = TraceTeleportGuide(*controller, origin, aimDirection, true);
            const auto& transition = confirmed.fTransition;
            if (!transition || transition->fRegion != preview->fTransition->fRegion ||
                transition->fWorld != preview->fTransition->fWorld) {
                if (preview->fAimInDestination)
                    hsStatusMessage("OpenXR movement: the subworld crossing changed before teleport release.");
                return false;
            }
            if (preview->fTransition->fFallStart) {
                if (!transition->fFallStart ||
                    transition->fFallStartsInDestination != preview->fTransition->fFallStartsInDestination)
                    return false;
                const auto& simToWorld = subworld ? subworld->GetLocalToWorld() : hsMatrix44::IdentityMatrix();
                const auto shown = preview->fSimToWorld * *preview->fTransition->fFallStart;
                const auto current = simToWorld * *transition->fFallStart;
                if (hsVector3(&shown, &current).MagnitudeSquared() >= .01f)
                    return false;
                const bool dropped = transition->fFallStartsInDestination
                    ? controller->TeleportTo(*transition->fDestination, std::nullopt, &transition->fWorld)
                    : controller->TeleportTo(*transition->fFallStart);
                if (dropped)
                    hsStatusMessage("OpenXR movement: teleported over the edge along a subworld transition.");
                return dropped;
            }
            if (transition->fFallStart || !preview->fTransition->fDestination || !transition->fDestination)
                return false;
            const float shift = hsVector3(&*transition->fDestination, &*preview->fTransition->fDestination).MagnitudeSquared();
            if (shift >= .01f) {
                hsStatusMessageF("OpenXR movement: the subworld landing moved {.2f} ft in destination space before release.",
                                 std::sqrt(shift));
                return false;
            }
            if (!controller->TeleportTo(*transition->fDestination, std::nullopt, &transition->fWorld)) {
                hsStatusMessage("OpenXR movement: the avatar controller declined a validated subworld landing.");
                return false;
            }
            hsStatusMessage("OpenXR movement: teleported across a subworld boundary.");
            return true;
        }
        if (!preview->fDestination && !preview->fDropDestination && !preview->fLadder && !preview->fSwim) {
            controller->FindTeleportLadder(preview->fArc.front(), preview->fAimDirection, true);
            if (preview->fSurface)
                controller->FindTeleportDestination(*preview->fSurface, preview->fArc.front(), true);
            return false;
        }
        // Confirm that the exact shot shown before release is still safe.
        const auto confirmed = TraceTeleportGuide(*controller, preview->fArc.front(), preview->fAimDirection);
        if (preview->fSwim) {
            const auto& swim = confirmed.fSwim;
            if (!swim || swim->fWater != preview->fSwim->fWater ||
                hsVector3(&swim->fDestination, &preview->fSwim->fDestination).MagnitudeSquared() >= .01f)
                return false;
            const auto* object = swim->fWater ? plSceneObject::ConvertNoRef(swim->fWater->ObjectIsLoaded()) : nullptr;
            auto* region = object ? plSwimRegionInterface::ConvertNoRef(
                object->GetGenericInterface(plSwimRegionInterface::Index())) : nullptr;
            if ((swim->fWater && !region) || !controller->TeleportTo(swim->fDestination))
                return false;
            auto* brain = plAvBrainSwim::ConvertNoRef(fLocalAvatar->GetCurrentBrain());
            if (!brain && region) {
                brain = new plAvBrainSwim();
                fLocalAvatar->PushBrain(brain);
            }
            if (brain)
                brain->SetTeleportSurface(region, swim->fSurfaceHeight);
            hsStatusMessage(region ? "OpenXR movement: teleported to swimming water."
                                   : "OpenXR movement: teleported onto shore.");
            return true;
        }
        if (preview->fLadder) {
            const auto& ladder = confirmed.fLadder;
            if (!ladder || ladder->fEntry != preview->fLadder->fEntry || ladder->fExit != preview->fLadder->fExit ||
                ladder->fDestinationWorld != preview->fLadder->fDestinationWorld ||
                hsVector3(&ladder->fDestination, &preview->fLadder->fDestination).MagnitudeSquared() >= .01f ||
                !controller->TeleportTo(ladder->fDestination, ladder->fHeading, &ladder->fDestinationWorld))
                return false;
            ResetTrackingCenter();
            hsStatusMessage("OpenXR movement: teleported to the opposite ladder exit.");
            return true;
        }
        if (preview->fDropDestination) {
            if (!confirmed.fDropDestination ||
                hsVector3(&*confirmed.fDropDestination, &*preview->fDropDestination).MagnitudeSquared() >= .01f ||
                !controller->TeleportTo(*confirmed.fDropDestination))
                return false;
            hsStatusMessage("OpenXR movement: teleported over the edge at the avatar's current height.");
            return true;
        }
        if (!preview->fDestination)
            return false;
        const bool teleported = confirmed.fDestination &&
            hsVector3(&*confirmed.fDestination, &*preview->fDestination).MagnitudeSquared() < .01f &&
            controller->TeleportTo(*confirmed.fDestination);
        if (teleported)
            hsStatusMessage("OpenXR movement: teleported to a validated landing.");
        return teleported;
    }

    static bool IsTeleportOriginObstructed(plPhysicalControllerCore& controller, const hsPoint3& origin)
    {
        hsPoint3 chest;
        controller.GetPositionSim(chest);
        chest.fZ += 4.f;
        return controller.TraceTeleportSegment(chest, origin).has_value();
    }

    void UpdateTeleportGuide()
    {
        if (fTeleportInput != TeleportInput::Aiming)
            return;
        // First-person tracking is set before simulation and its camera
        // origin is rebuilt by the camera update after simulation.
        auto* controller = GetLocalController();
        const auto* tracking = GetTrackingOrigin();
        if (!controller || !tracking || !fTeleportAim || HasBlockingMenu() || IsLinkTransition()) {
            CancelTeleport();
            return;
        }
        const auto worldAim = *tracking * *fTeleportAim;
        const auto* subworld = controller->GetSubworldCI();
        const auto aim = subworld ? subworld->GetWorldToLocal() * worldAim : worldAim;
        const auto origin = aim.GetTranslate();
        if (IsTeleportOriginObstructed(*controller, origin)) {
            fTeleportGuide.reset();
            return;
        }
        const auto forward = aim * hsVector3(0.f, 0.f, 1.f);
        auto& guide = fTeleportGuide.emplace(TraceTeleportGuide(*controller, origin, forward));
        guide.fSimToWorld = subworld ? subworld->GetLocalToWorld() : hsMatrix44::IdentityMatrix();
        if (guide.fTransition && guide.fTransition->fDestination && !guide.fTransition->fFallStart) {
            if (const auto* destination = GetTeleportWorldCoords(guide.fTransition->fWorld))
                guide.fAimInDestination = destination->GetWorldToLocal() * worldAim;
        }
    }

    void PrepareSimulation()
    {
        auto* controller = GetLocalController();
        auto* camera = plVirtualCam1::Instance();
        auto* current = controller ? fLocalAvatar->GetCurrentBrain() : nullptr;
        auto* swim = plAvBrainSwim::ConvertNoRef(current);
        const auto* brain = plAvBrainHuman::ConvertNoRef(swim ? fLocalAvatar->GetNextBrain(swim) : current);
        const bool swimming = swim && swim->IsSwimming();
        const bool avatarView = camera && !camera->HasVRAuthoredView() &&
            ((swimming && fWantsFirstPerson && !camera->HasScriptedCameraOverride()) ||
             ShouldKeepAvatarView(*camera) ||
             (camera->Is1stPersonCamera() && !camera->HasScriptedCamera() && !fAnimatedTrackingOrigin));
        const bool canUseVRLocomotion = fStereo && fRoomScaleHead && fTrackingCenter && brain &&
            controller->IsEnabled() && !controller->IsSeeking() && !fLocalAvatar->IsInputSuspended() &&
            !fLocalAvatar->IsAttachedToObject() && avatarView && !HasBlockingMenu() && !IsLinkTransition();
        // Platform riding can cover an entire arena. A collision-checked
        // teleport can start there even when room-scale walking is suspended.
        const bool teleported = UpdateTeleport(controller, canUseVRLocomotion &&
            (swim ? swim->CanTeleport() : brain->CanTeleport()));
        hsVector3 worldDisplacement(0.f, 0.f, 0.f);
        if (canUseVRLocomotion && !teleported && !swimming && brain->CanWalkRoomScale()) {
            if (fLastRoomScaleHead) {
                hsVector3 step = *fRoomScaleHead - *fLastRoomScaleHead;
                step.fY = 0.f;
                if (step.MagnitudeSquared() <= kRoomScaleMaxSample * kRoomScaleMaxSample)
                    fPendingRoomScaleStep += step;
                else
                    fPendingRoomScaleStep.Set(0.f, 0.f, 0.f);
            }
            fLastRoomScaleHead = fRoomScaleHead;

            if (fPendingRoomScaleStep.MagnitudeSquared() >= kRoomScaleDeadband * kRoomScaleDeadband) {
                const auto* avatar = fLocalAvatar->GetTarget(0);
                const auto* coords = avatar ? avatar->GetCoordinateInterface() : nullptr;
                if (coords) {
                    hsVector3 forward = coords->GetLocalToWorld().GetAxis(hsMatrix44::kView);
                    forward.fZ = 0.f;
                    if (forward.MagnitudeSquared() > .01f) {
                        forward.Normalize();
                        const auto right = forward % hsVector3(0.f, 0.f, 1.f);
                        const auto step = fTrackingYawInverse * fPendingRoomScaleStep;
                        worldDisplacement = right * step.fX + forward * step.fZ;
                    }
                }
            }
        } else {
            fLastRoomScaleHead.reset();
            fPendingRoomScaleStep.Set(0.f, 0.f, 0.f);
        }
        fSubmittedRoomScaleStep = !worldDisplacement.IsEmpty();
        if (controller)
            controller->SetRoomScaleDisplacement(worldDisplacement);
    }

    void FinishSimulation()
    {
        const auto* controller = GetLocalController();
        if (!fTrackingCenter || !controller)
            return;

        hsVector3 centerShift(0.f, 0.f, 0.f);
        if (controller->RoomScaleStepRan()) {
            fInterpolatingRoomScaleStep.Set(0.f, 0.f, 0.f);
            if (controller->RoomScaleStepConsumed()) {
                // Consume the requested step even at a wall. The rendered view
                // then stops with the capsule instead of passing through it.
                centerShift = fPendingRoomScaleStep;
                *fTrackingCenter += centerShift;
                fInterpolatingRoomScaleStep = centerShift;
                if (!fLoggedRoomScale) {
                    hsStatusMessage("OpenXR movement: room-scale displacement reached the walking controller.");
                    fLoggedRoomScale = true;
                }
            }
            if (fSubmittedRoomScaleStep)
                fPendingRoomScaleStep.Set(0.f, 0.f, 0.f);
        }
        const auto viewOffset = fInterpolatingRoomScaleStep * controller->GetRoomScaleInterpolationRemaining();
        const auto localShift = fTrackingYawInverse * (viewOffset - fRoomScaleViewOffset - centerShift);
        fRoomScaleViewOffset = viewOffset;
        if (localShift.IsEmpty())
            return;

        const auto adjust = [&localShift](std::optional<hsMatrix44>& pose) {
            if (pose) {
                const auto position = pose->GetTranslate() + localShift;
                pose->SetTranslate(&position);
            }
        };
        adjust(fHeadTransform);
        for (auto& grip : fGripTransforms)
            adjust(grip);
        adjust(fAimTransform);
        if (auto* camera = plVirtualCam1::Instance())
            camera->SetFirstPersonTracking(fHeadTransform);
    }

    void SetScreenButton(bool down)
    {
        if (fScreenPointerDown == down)
            return;
        fScreenPointerDown = down;
        if (plInputManager* input = plInputManager::GetInstance()) {
            plIMouseBEventMsg button;
            button.fButton = down ? kLeftButtonDown : kLeftButtonUp;
            input->MsgReceive(&button);
        }
    }

    void ClearStandalonePointer()
    {
        if (auto* dialog = fStandalonePointerDialog
                ? pfGUIDialogMod::ConvertNoRef(fStandalonePointerDialog->ObjectIsLoaded()) : nullptr;
            dialog && dialog->IsEnabled()) {
            dialog->UpdateInterestingThings(-1.f, -1.f, 0, false);
            if (fStandalonePointerDown)
                dialog->HandleMouseEvent(pfGameGUIMgr::kMouseUp, -1.f, -1.f, 0.f, 0);
        }
        fStandalonePointerDialog = nullptr;
        fStandalonePointerDown = false;
        fStandaloneCursor.reset();
        fPanelDrag.reset();
        fMiniKIPressedPoint.reset();
    }

    void ClearScreenPointer()
    {
        SetScreenButton(false);
        ClearStandalonePointer();
        fScreenPointerActive = false;
        fNexusCursor.reset();
    }

    void RefreshNexusSurface(const pfGUIDialogMod* dialog)
    {
        fNexusSurface.clear();
        const auto* render = dialog ? dialog->GetRenderMod() : nullptr;
        if (!render || !render->GetNodeKey())
            return;
        const auto& location = render->GetNodeKey()->GetUoid().GetLocation();
        const plUoid backdrop(location, plSceneObject::Index(), dialog->GetWorldBackdrop());
        const plKey key = hsgResMgr::ResMgr()->FindKey(backdrop);
        const auto* object = key ? plSceneObject::ConvertNoRef(key->ObjectIsLoaded()) : nullptr;
        const auto* draw = object ? object->GetDrawInterface() : nullptr;
        if (!draw)
            return;

        // The backdrop can move after the dialog is shown. Read the current
        // positions and transforms from the same spans as the stereo renderer.
        plAccessGeometry access;
        for (size_t i = 0; i < draw->GetNumDrawables(); ++i) {
            auto* drawable = plDrawableSpans::ConvertNoRef(draw->GetDrawable(i));
            const auto meshIndex = draw->GetDrawableMeshIndex(i);
            if (!drawable || meshIndex == uint32_t(-1))
                continue;
            const auto& indices = drawable->GetDISpans(meshIndex);
            if (indices.IsMatrixOnly())
                continue;
            for (size_t j = 0; j < indices.GetCount(); ++j) {
                plAccessSpan span;
                access.OpenRO(drawable, indices[j], span, false);
                if (span.HasAccessTri()) {
                    const auto& mesh = span.AccessTri();
                    if (mesh.HasPositions() && mesh.TriCount() != 0 && mesh.fTris) {
                        const auto& transform = span.GetLocalToWorld();
                        plAccTriIterator triangle(&mesh);
                        for (triangle.Begin(); triangle.More(); triangle.Advance()) {
                            fNexusSurface.push_back({ transform * triangle.Position(0),
                                                      transform * triangle.Position(1),
                                                      transform * triangle.Position(2) });
                        }
                    }
                }
                access.Close(span);
            }
        }
    }

    std::optional<hsPoint3> HitNexusSurface(const hsPoint3& origin, const hsVector3& direction) const
    {
        std::optional<float> nearest;
        for (const auto& triangle : fNexusSurface) {
            const hsVector3 edge1(&triangle[1], &triangle[0]);
            const hsVector3 edge2(&triangle[2], &triangle[0]);
            const hsVector3 across = direction % edge2;
            const float determinant = edge1 * across;
            if (std::abs(determinant) < 1.e-6f)
                continue;

            const hsVector3 offset(&origin, &triangle[0]);
            const float u = (offset * across) / determinant;
            if (u < 0.f || u > 1.f)
                continue;

            const hsVector3 along = offset % edge1;
            const float v = (direction * along) / determinant;
            if (v < 0.f || u + v > 1.f)
                continue;

            const float distance = (edge2 * along) / determinant;
            if (distance > 0.f && (!nearest || distance < *nearest))
                nearest = distance;
        }
        if (nearest)
            return origin + direction * *nearest;
        return std::nullopt;
    }

    void UpdateMenuAnchor(XrTime time)
    {
        const bool hadSurface = !fNexusSurface.empty();
        RefreshNexusSurface(fStereo ? GetWorldPanelDialog() : nullptr);
        if (!fNexusSurface.empty()) {
            if (!hadSurface)
                hsStatusMessageF("OpenXR interaction: placed the Nexus panel on its authored mesh ({} triangles).",
                                 fNexusSurface.size());
            if (!HasModalMenu() && !cyMisc::fVRSettings.fPanelOpen) {
                fMenuAnchor.reset();
                return;
            }
        } else {
            fLoggedNexusMiss = false;
            fNexusTrackingToWorld.reset();
            fNexusCursor.reset();
        }
        if (!UsesAnchoredMenu()) {
            fMenuAnchor.reset();
        } else if (!fMenuAnchor) {
            XrPosef head;
            if (LocateTrackedPose(fHeadSpace, fLocalSpace, time, head)) {
                fMenuAnchor = LocalPose(head);
                hsStatusMessage("OpenXR interaction: anchored the menu and controller cursor in tracking space.");
            }
        }
    }

    static bool IsPanelButton(pfGUIControlMod* control)
    {
        return pfGUIButtonMod::ConvertNoRef(control) || pfGUICheckBoxCtrl::ConvertNoRef(control);
    }

    static bool IsPanelControlAvailable(pfGUIControlMod& control)
    {
        return control.IsVisible() && control.IsEnabled() && !control.HasFlag(pfGUIControlMod::kIntangible);
    }

    static pfGUIControlMod* FindPanelControl(const pfGUIDialogMod& panel, const hsPoint3& point)
    {
        pfGUIControlMod* hit = nullptr;
        for (size_t i = 0; i < panel.GetNumControls(); ++i) {
            auto* control = panel.GetControl(i);
            auto filtered = point;
            if (control && IsPanelControlAvailable(*control) && control->PointInBounds(point) &&
                (!hit || control->GetScreenMinZ() < hit->GetScreenMinZ()) && control->FilterMousePosition(filtered))
                hit = control;
        }
        return hit;
    }

    static float PanelDistanceSquared(const hsPoint3& first, const hsPoint3& second, float aspect)
    {
        const float x = (first.fX - second.fX) * aspect;
        const float y = first.fY - second.fY;
        return x * x + y * y;
    }

    static pfGUIControlMod* FindNearbyPanelButton(const pfGUIDialogMod& panel, hsPoint3& point, float aspect)
    {
        constexpr float kButtonTolerance = .016f;
        float bestDistance = kButtonTolerance * kButtonTolerance;
        pfGUIControlMod* best = nullptr;
        auto bestPoint = point;
        for (size_t i = 0; i < panel.GetNumControls(); ++i) {
            auto* control = panel.GetControl(i);
            if (!IsPanelButton(control) || !IsPanelControlAvailable(*control))
                continue;
            const auto& bounds = control->GetBounds();
            if (bounds.GetType() != kBoundsNormal)
                continue;
            const auto& low = bounds.GetMins();
            const auto& high = bounds.GetMaxs();
            const float insetX = std::min(.001f, (high.fX - low.fX) * .25f);
            const float insetY = std::min(.001f, (high.fY - low.fY) * .25f);
            hsPoint3 candidate(std::clamp(point.fX, low.fX + insetX, high.fX - insetX),
                              std::clamp(point.fY, low.fY + insetY, high.fY - insetY), 0.f);
            const float distance = PanelDistanceSquared(point, candidate, aspect);
            if (distance >= bestDistance)
                continue;
            if (FindPanelControl(panel, candidate) != control) {
                candidate.Set((low.fX + high.fX) * .5f, (low.fY + high.fY) * .5f, 0.f);
                if (FindPanelControl(panel, candidate) != control)
                    continue;
            }
            best = control;
            bestDistance = distance;
            bestPoint = candidate;
        }
        point = bestPoint;
        return best;
    }

    bool UpdateStandalonePointer(const hsMatrix44& aim, const hsPoint3& hit, float aspect)
    {
        auto* gui = pfGameGUIMgr::GetInstance();
        if (!gui)
            return false;
        const bool captured = fStandalonePointerDown || fPanelDrag.has_value();
        const float halfWidth = kDisplayDistance * kScreenHalfWidth;
        for (auto* panel = gui->GetActiveDialogs(); panel; panel = panel->GetNext()) {
            if (panel->GetPresentation() != pfGUIDialogMod::Presentation::IndependentPanel ||
                (captured && panel->GetKey() != fStandalonePointerDialog))
                continue;
            const auto bounds = StandalonePanelBounds(*panel);
            const bool miniKI = IsMiniKIPanel(*panel);
            const float panelScale = StandalonePanelScale(*panel);
            const float width = 2.f * halfWidth * panelScale;
            const hsPoint3 rawPoint(.5f + hit.fX / width, .5f - hit.fY * aspect / width, 0.f);
            auto offset = StandalonePanelOffset(bounds, panelScale, *panel);
            hsPoint3 point = rawPoint - offset;

            if (fPanelDrag) {
                // Keep the authored controls in their viewport while translating the VR projection.
                constexpr float kDragThreshold = .025f;
                auto& drag = *fPanelDrag;
                if (!drag.fActive && fPointerTrigger == true &&
                    PanelDistanceSquared(point, drag.fPoint, aspect) > kDragThreshold * kDragThreshold)
                    drag.fActive = true;
                if (drag.fActive) {
                    auto& saved = miniKI ? fMiniKIOffset : fJalakPanelOffset;
                    saved.emplace(&rawPoint, &drag.fPoint);
                    offset = StandalonePanelOffset(bounds, panelScale, *panel);
                    saved = offset;
                    point = rawPoint - offset;
                }
                if (fPointerTrigger != true)
                    fPanelDrag.reset();
            }
            auto* control = FindPanelControl(*panel, point);
            if (miniKI && !fPanelDrag) {
                constexpr float kClickSlop = .025f;
                if (fMiniKIPressedPoint &&
                    PanelDistanceSquared(point, *fMiniKIPressedPoint, aspect) < kClickSlop * kClickSlop) {
                    point = *fMiniKIPressedPoint;
                    control = FindPanelControl(*panel, point);
                } else if (fMiniKIPressedPoint) {
                    fMiniKIPressedPoint.reset();
                } else if (!captured && (!control || pfGUIDragBarCtrl::ConvertNoRef(control))) {
                    if (auto* button = FindNearbyPanelButton(*panel, point, aspect))
                        control = button;
                }
            }
            if (!control && !captured)
                continue;

            if (fStandalonePointerDialog != panel->GetKey()) {
                ClearStandalonePointer();
                fStandalonePointerDialog = panel->GetKey();
            }
            if (miniKI && fSelectPressed && IsPanelButton(control))
                fMiniKIPressedPoint = point;
            if (fSelectPressed && bounds.GetType() == kBoundsNormal) {
                auto* bar = pfGUIDragBarCtrl::ConvertNoRef(control);
                if (bar && !bar->IsAnchored()) {
                    fPanelDrag = PanelDrag{point};
                    fSelectPressed = false;
                }
            }

            // Each dialog has its own inverse projection. Sending these coordinates
            // through the desktop dialog stack can hit a different panel's controls.
            panel->UpdateInterestingThings(point.fX, point.fY, 0, false);
            if (fSelectPressed && control) {
                fStandalonePointerDown = true;
                fSelectPressed = false;
                panel->HandleMouseEvent(pfGameGUIMgr::kMouseDown, point.fX, point.fY, 0.f, 0);
            } else if (fStandalonePointerDown && fPointerTrigger != true) {
                fStandalonePointerDown = false;
                fMiniKIPressedPoint.reset();
                panel->HandleMouseEvent(pfGameGUIMgr::kMouseUp, point.fX, point.fY, 0.f, 0);
            } else {
                const auto event = fStandalonePointerDown ? pfGameGUIMgr::kMouseDrag : pfGameGUIMgr::kMouseMove;
                panel->HandleMouseEvent(event, point.fX, point.fY, 0.f, 0);
            }

            const hsPoint3 projected(.5f + (point.fX + offset.fX - .5f) * panelScale,
                                     .5f + (point.fY + offset.fY - .5f) * panelScale, 0.f);
            const hsPoint3 beamEnd((projected.fX - .5f) * 2.f * halfWidth,
                                   (.5f - projected.fY) * 2.f * halfWidth / aspect, hit.fZ);
            fStandaloneCursor = projected;
            fPanelAimBeam = MakeAimBeam(aim, beamEnd);
            return true;
        }
        ClearStandalonePointer();
        return false;
    }

    void UpdateScreenPointer(XrTime time, bool actionsSynced)
    {
        fSettingsCursor.reset();
        const bool settingsOpen = cyMisc::fVRSettings.fPanelOpen;
        if (settingsOpen && IsLinkTransition()) {
            CloseSettingsPanel(false);
            return;
        }
        fNexusAimBeam.reset();
        fPanelAimBeam.reset();
        fNexusAimCanSelect = false;
        plNetClientApp* net = plNetClientApp::GetInstance();
        plInputManager* input = plInputManager::GetInstance();
        plClient* client = plClient::GetInstance();
        const bool menu = UsesAnchoredMenu();
        const auto* independent = GetStandalonePanel();
        if (!independent)
            ClearStandalonePointer();
        auto* nexus = GetNexusPointerDialog();
        const bool worldMenu = nexus != nullptr;
        XrPosef aim;
        if (!actionsSynced || !net || !net->GetFlagsBit(plNetClientApp::kPlayingGame) || IsLinkTransition() ||
            !HasScreenCursor() || !input || !client || !client->GetPipeline() ||
            (worldMenu && !fNexusTrackingToWorld) ||
            (menu && !independent && !worldMenu && !fMenuAnchor) ||
            !LocateActionPose(fAimAction, fHandPaths[fPointerHand], fAimSpaces[fPointerHand],
                              menu && !independent ? fLocalSpace : fHeadSpace, time, aim)) {
            if (worldMenu) {
                if (auto* scene = plSceneInputInterface::GetInstance())
                    scene->ClearControllerAim();
            }
            ClearScreenPointer();
            if (settingsOpen)
                fSettingsPanel.UpdatePointer(std::nullopt, false, actionsSynced && fPointerTrigger == true);
            return;
        }

        auto aimTransform = LocalPose(aim);
        if (worldMenu) {
            aimTransform = *fNexusTrackingToWorld * aimTransform;
        } else if (menu && !independent) {
            hsMatrix44 trackingToMenu;
            fMenuAnchor->GetInverse(&trackingToMenu);
            aimTransform = trackingToMenu * aimTransform;
        }
        const hsVector3 forward = aimTransform * hsVector3(0.f, 0.f, 1.f);
        const hsPoint3 origin = menu ? aimTransform.GetTranslate() : hsPoint3(0.f, 0.f, 0.f);
        float x, y;
        if (worldMenu) {
            fNexusCursor = HitNexusSurface(origin, forward);
            const float panelDistance = fNexusCursor ? hsVector3(&*fNexusCursor, &origin) * forward : kInteractionRange;
            auto beamEnd = fNexusCursor.value_or(origin + forward * 8.f);
            bool worldTarget = false;
            if (auto* scene = plSceneInputInterface::GetInstance()) {
                // The backdrop occludes scene objects behind it. Allow a small
                // tolerance where a button's click proxy touches the panel.
                const float range = std::min(panelDistance + 0.05f, kInteractionRange);
                auto sceneHit = beamEnd;
                TraceSceneAim(*scene, origin, forward, range, sceneHit, worldTarget);
                if (worldTarget && !fScreenPointerDown)
                    beamEnd = sceneHit;
            }
            fNexusAimCanSelect = worldTarget || fNexusCursor.has_value();
            fNexusAimBeam = MakeAimBeam(aimTransform, beamEnd);
            if (worldTarget && !fScreenPointerDown) {
                fSelectPressed = false;
                ClearScreenPointer();
                return;
            }
            if (!fNexusCursor) {
                if (fSelectPressed && !fLoggedNexusMiss) {
                    hsBounds3 bounds;
                    for (const auto& triangle : fNexusSurface)
                        for (const auto& vertex : triangle)
                            bounds.Union(&vertex);
                    const auto& low = bounds.GetMins();
                    const auto& high = bounds.GetMaxs();
                    hsStatusMessageF("OpenXR interaction: Nexus ray missed from ({.2f}, {.2f}, {.2f}) toward ({.2f}, {.2f}, {.2f}).",
                                     origin.fX, origin.fY, origin.fZ, forward.fX, forward.fY, forward.fZ);
                    hsStatusMessageF("OpenXR interaction: Nexus surface bounds ({.2f}, {.2f}, {.2f}) to ({.2f}, {.2f}, {.2f}).",
                                     low.fX, low.fY, low.fZ, high.fX, high.fY, high.fZ);
                    fLoggedNexusMiss = true;
                }
                ClearScreenPointer();
                return;
            }
            const auto screen = nexus->WorldToScreenPoint(*fNexusCursor);
            if (screen.fZ <= 0.f || !std::isfinite(screen.fX) || !std::isfinite(screen.fY)) {
                ClearScreenPointer();
                return;
            }
            x = screen.fX;
            y = screen.fY;
        } else {
            if (forward.fZ < 0.1f || origin.fZ >= kDisplayDistance) {
                ClearScreenPointer();
                if (settingsOpen)
                    fSettingsPanel.UpdatePointer(std::nullopt, false, fPointerTrigger == true);
                return;
            }
            auto hit = origin + forward * ((kDisplayDistance - origin.fZ) / forward.fZ);
            const float scale = 0.5f / (kDisplayDistance * kScreenHalfWidth);
            const float aspect = plVirtualCam1::GetAspectRatio();
            x = 0.5f + hit.fX * scale;
            y = 0.5f - hit.fY * scale * aspect;
            if (settingsOpen) {
                const auto panelScale = SettingsPanelScale(plVirtualCam1::GetAspectRatio());
                const hsPoint3 panelPoint(.5f + (x - .5f) / panelScale.fX,
                                          .5f + (y - .5f) / panelScale.fY, 0.f);
                if (panelPoint.fX >= 0.f && panelPoint.fX <= 1.f && panelPoint.fY >= 0.f && panelPoint.fY <= 1.f)
                    fSettingsCursor.emplace(x, y, 0.f);
                ClearScreenPointer();
                const auto action = fSettingsPanel.UpdatePointer(panelPoint, fSelectPressed, fPointerTrigger == true);
                fSelectPressed = false;
                if (action != plOpenXRSettingsPanel::Action::None)
                    CloseSettingsPanel(action == plOpenXRSettingsPanel::Action::Back);
                return;
            }
            if (independent) {
                SetScreenButton(false);
                fScreenPointerActive = UpdateStandalonePointer(aimTransform, hit, aspect);
                return;
            }
        }
        const bool inside = x >= 0.f && x <= 1.f && y >= 0.f && y <= 1.f;
        if (!inside)
            fNexusCursor.reset();
        plIMouseXEventMsg moveX;
        moveX.fX = std::clamp(x, 0.f, 1.f);
        moveX.fWx = static_cast<int>(moveX.fX * client->GetPipeline()->Width());
        input->MsgReceive(&moveX);
        plIMouseYEventMsg moveY;
        moveY.fY = std::clamp(y, 0.f, 1.f);
        moveY.fWy = static_cast<int>(moveY.fY * client->GetPipeline()->Height());
        input->MsgReceive(&moveY);

        if (!fScreenPointerActive) {
            hsStatusMessage("OpenXR interaction: controller cursor active.");
            fScreenPointerActive = true;
        }
        if (fSelectPressed && inside) {
            if (worldMenu)
                hsStatusMessageF("OpenXR interaction: Nexus cursor click at ({.3f}, {.3f}).", x, y);
            else
                hsStatusMessage("OpenXR interaction: controller cursor click.");
            SetScreenButton(true);
            fSelectPressed = false;
        } else if (fPointerTrigger != true) {
            SetScreenButton(false);
        }
    }

    void UpdateDesktopTracking()
    {
        if (plVirtualCam1* camera = plVirtualCam1::Instance()) {
            const bool authoredView = camera->HasVRAuthoredView();
            camera->SetKeepFirstPersonForInteractions(fStereo && fSessionRunning && fWantsFirstPerson && !authoredView);
            camera->SetFirstPersonTracking(authoredView ? std::nullopt : fHeadTransform);
        }

        const bool tracked[] = { fHeadTransform.has_value(), fGripTransforms[0].has_value(),
                                 fGripTransforms[1].has_value() };
        constexpr const char* poseNames[] = { "head", "left grip", "right grip" };
        for (size_t i = 0; i < fPoseTracked.size(); ++i) {
            if (fPoseTracked[i] != tracked[i]) {
                hsStatusMessageF("OpenXR tracking: {} {}.", poseNames[i],
                                 tracked[i] ? "tracked" : "unavailable");
                fPoseTracked[i] = tracked[i];
            }
        }
    }

    void UpdateInteraction()
    {
        if (fPendingFrame)
            UpdateAnimatedView(fPendingFrame->predictedDisplayTime);
        UpdateTeleportGuide();
        fAimBeam.reset();
        plSceneInputInterface* scene = plSceneInputInterface::GetInstance();
        if (!scene)
            return;
        if (IsLinkTransition()) {
            scene->ClearControllerAim();
            return;
        }
        if (GetNexusPointerDialog())
            return;

        std::optional<hsMatrix44> worldAim;
        const auto mode = GetPointerMode();
        const bool outsidePanel = GetStandalonePanel() && !fScreenPointerActive;
        const bool fixedAim = mode == PointerMode::FixedWorld ||
            (outsidePanel && CanAimWhileSeated() && !GetTrackingOrigin());
        if (fixedAim && fFixedAimTransform && fPendingFrame) {
            auto* client = plClient::GetInstance();
            if (client && client->GetPipeline()) {
                const auto trackingToWorld = StereoOrigin(*client->GetPipeline(), fPendingFrame->predictedDisplayTime);
                if (trackingToWorld)
                    worldAim = *trackingToWorld * *fFixedAimTransform;
            }
        } else if (!fixedAim && (mode == PointerMode::World || outsidePanel) && fAimTransform) {
            if (const auto* origin = GetTrackingOrigin())
                worldAim = *origin * *fAimTransform;
        }
        if (!worldAim) {
            scene->ClearControllerAim();
            return;
        }

        const hsPoint3 origin = worldAim->GetTranslate();
        const hsVector3 forward = *worldAim * hsVector3(0.f, 0.f, 1.f);
        hsPoint3 beamEnd = origin + forward * 8.f;
        if (TraceSceneAim(*scene, origin, forward, kInteractionRange, beamEnd, fAimCanSelect)) {
            if (!fAimCanSelect && fNearbyMarker) {
                const auto* script = plPythonFileMod::ConvertNoRef(fNearbyMarker->ObjectIsLoaded());
                const auto* marker = script && script->GetNumTargets() ? script->GetTarget(0) : nullptr;
                if (marker) {
                    hsBounds3 bounds;
                    bounds.MakeEmpty();
                    CollectMarkerBounds(marker, bounds);
                    if (bounds.GetType() == kBoundsNormal) {
                        const auto center = bounds.GetCenter();
                        const hsVector3 toMarker(&center, &origin);
                        const float distance = toMarker * forward;
                        const float radius = std::max(.25f, (bounds.GetMaxs() - center).Magnitude());
                        if (distance > 0.f && distance <= kInteractionRange &&
                            (toMarker - forward * distance).MagnitudeSquared() <= radius * radius) {
                            beamEnd = origin + forward * distance;
                            fAimCanSelect = true;
                            if (fSelectPressed && !fScreenPointerDown) {
                                hsStatusMessageF("OpenXR interaction: selected Great Zero marker {}.", fNearbyMarkerNumber);
                                auto* capture = new pfKIMsg(pfKIMsg::kVRCaptureGZMarker);
                                capture->SetIntValue(fNearbyMarkerNumber);
                                capture->Send();
                            }
                        }
                    }
                }
            }
            fAimBeam = MakeAimBeam(*worldAim, beamEnd);
        }
    }

    static void CollectMarkerBounds(const plSceneObject* object, hsBounds3& bounds)
    {
        if (const auto* draw = object->GetDrawInterface()) {
            const auto worldBounds = draw->GetWorldBounds();
            if (worldBounds.GetType() == kBoundsNormal)
                bounds.Union(&worldBounds);
        }
        if (const auto* coords = object->GetCoordinateInterface()) {
            for (size_t i = 0; i < coords->GetNumChildren(); ++i) {
                const auto* child = coords->GetChild(i);
                if (child && child->GetOwner())
                    CollectMarkerBounds(child->GetOwner(), bounds);
            }
        }
    }

    bool TraceSceneAim(plSceneInputInterface& scene, const hsPoint3& origin, const hsVector3& forward,
                       float range, hsPoint3& beamEnd, bool& canSelect) const
    {
        const float startOffset = std::min(0.1f, range * 0.5f);
        return scene.UpdateControllerAim(origin + forward * startOffset, origin + forward * range,
                                         fPointerTrigger == true, fSelectPressed && !fScreenPointerDown,
                                         beamEnd, canSelect);
    }

    static std::optional<hsMatrix44> MakeAimBeam(hsMatrix44 aim, const hsPoint3& beamEnd)
    {
        const hsPoint3 origin = aim.GetTranslate();
        const hsVector3 forward = aim * hsVector3(0.f, 0.f, 1.f);
        const float length = hsVector3(&beamEnd, &origin) * forward;
        if (length <= 0.1f)
            return std::nullopt;
        const hsPoint3 center = origin + forward * (length * 0.5f);
        aim.SetTranslate(&center);
        return MarkerTransform(aim, length);
    }

    static hsMatrix44 MarkerTransform(hsMatrix44 pose, float length = 1.f)
    {
        // The mesh uses +Y forward and +Z up. The camera basis uses +Z forward.
        for (size_t row = 0; row < 3; ++row) {
            std::swap(pose.fMap[row][1], pose.fMap[row][2]);
            pose.fMap[row][1] *= length;
        }
        pose.NotIdentity();
        return pose;
    }

    static void CreateMarker(ControllerMarker& marker, const char* name, const hsColorRGBA& color,
                             float width, float length, float height)
    {
        auto* material = new hsGMaterial;
        hsgResMgr::ResMgr()->NewKey(name, material, plLocation::kGlobalFixedLoc);
        plLayer* layer = material->MakeBaseLayer();
        layer->SetRuntimeColor(color);
        layer->SetPreshadeColor(color);
        layer->SetAmbientColor(color);
        layer->SetShadeFlags(hsGMatState::kShadeNoShade | hsGMatState::kShadeReallyNoFog);

        std::vector<uint32_t> indices;
        marker.fDrawable = plDrawableGenerator::GenerateBoxDrawable(
            width, length, height, material, hsMatrix44::IdentityMatrix(), false, &color, &indices);
        marker.fSpan = indices.front();
        marker.fDrawable->GetKey()->RefObject();
    }

    static bool DrawMarker(plPipeline* pipeline, const ControllerMarker& marker, const hsMatrix44& localToWorld)
    {
        hsMatrix44 worldToLocal;
        localToWorld.GetInverse(&worldToLocal);
        marker.fDrawable->SetTransform(marker.fSpan, localToWorld, worldToLocal);
        std::vector<int16_t> visible;
        if (!pipeline->PreRender(marker.fDrawable, visible) ||
            !pipeline->PrepForRender(marker.fDrawable, visible))
            return false;
        pipeline->Render(marker.fDrawable, visible);
        return true;
    }

    bool UseHandMarker(size_t hand, const char* reason)
    {
        if (fHandFallback[hand] != reason) {
            hsStatusMessageF("OpenXR stereo: using the {} hand marker ({}).", hand == 0 ? "left" : "right", reason);
            fHandFallback[hand] = reason;
        }
        return false;
    }

    bool GetAnimatedWrist(size_t hand, hsMatrix44& handToWorld)
    {
        const bool left = hand == 0;
        const auto boneCoords = [this](uint32_t id) -> const plCoordinateInterface* {
            const auto* bone = fLocalAvatar->FindBone(id);
            return bone ? bone->GetCoordinateInterface() : nullptr;
        };
        const auto* wrist = boneCoords(left ? plAvBrainHuman::LHand : plAvBrainHuman::RHand);
        const auto* middle = boneCoords(left ? plAvBrainHuman::LMiddleFinger1 : plAvBrainHuman::RMiddleFinger1);
        const auto* index = boneCoords(left ? plAvBrainHuman::LPointerFinger1 : plAvBrainHuman::RPointerFinger1);
        const auto* ring = boneCoords(left ? plAvBrainHuman::LRingFinger1 : plAvBrainHuman::RRingFinger1);
        if (!wrist || !middle || !index || !ring)
            return UseHandMarker(hand, "hand bones unavailable");

        const hsPoint3 wristPos = wrist->GetLocalToWorld().GetTranslate();
        const hsPoint3 middlePos = middle->GetLocalToWorld().GetTranslate();
        const hsPoint3 indexPos = index->GetLocalToWorld().GetTranslate();
        const hsPoint3 ringPos = ring->GetLocalToWorld().GetTranslate();
        hsVector3 forward(&middlePos, &wristPos);
        hsVector3 across(left ? &indexPos : &ringPos, left ? &ringPos : &indexPos);
        if (forward.MagnitudeSquared() < 0.0001f)
            return UseHandMarker(hand, "invalid wrist pose");
        forward.Normalize();
        across -= forward * (across * forward);
        if (across.MagnitudeSquared() < 0.0001f)
            return UseHandMarker(hand, "invalid finger pose");
        across.Normalize();
        const hsVector3 up = across % forward;
        handToWorld.Reset();
        for (int row = 0; row < 3; ++row) {
            handToWorld.fMap[row][0] = across[row];
            handToWorld.fMap[row][1] = forward[row];
            handToWorld.fMap[row][2] = up[row];
        }
        handToWorld.SetTranslate(&wristPos);
        return true;
    }

    static hsMatrix44 BlendPose(const hsMatrix44& from, const hsMatrix44& to, float weight)
    {
        if (weight == 0.f)
            return from;
        if (weight == 1.f)
            return to;

        // Plasma camera transforms are left-handed. A quaternion can only
        // represent a proper rotation, so remove and then restore the mirror.
        const bool mirrored = from.GetParity();
        hsMatrix44 fromRotation = from;
        hsMatrix44 toRotation = to;
        if (mirrored) {
            for (int row = 0; row < 3; ++row) {
                fromRotation.fMap[row][0] = -fromRotation.fMap[row][0];
                toRotation.fMap[row][0] = -toRotation.fMap[row][0];
            }
        }
        hsQuat rotation;
        rotation.SetFromSlerp(hsQuat::QuatFromMatrix44(fromRotation), hsQuat::QuatFromMatrix44(toRotation), weight);
        rotation.Normalize();
        hsMatrix44 pose;
        rotation.MakeMatrix(&pose);
        if (mirrored) {
            for (int row = 0; row < 3; ++row)
                pose.fMap[row][0] = -pose.fMap[row][0];
        }
        const auto position = from.GetTranslate() * (1.f - weight) + to.GetTranslate() * weight;
        pose.SetTranslate(&position);
        return pose;
    }

    static hsMatrix44 RigidPose(const plCoordinateInterface& coords)
    {
        const auto& transform = coords.GetLocalToWorld();
        hsMatrix44 pose = transform;
        for (int col = 0; col < 3; ++col) {
            hsVector3 axis(pose.fMap[0][col], pose.fMap[1][col], pose.fMap[2][col]);
            if (axis.MagnitudeSquared() > 1e-8f) {
                axis.Normalize();
                for (int row = 0; row < 3; ++row)
                    pose.fMap[row][col] = axis[row];
            }
        }
        return pose;
    }

    static float PoseAngle(const hsMatrix44& from, const hsMatrix44& to)
    {
        float trace = 0.f;
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 3; ++col)
                trace += from.fMap[row][col] * to.fMap[row][col];
        return std::acos(std::clamp((trace - 1.f) * .5f, -1.f, 1.f));
    }

    static hsMatrix44 SmoothAnimatedHead(const hsMatrix44& from, const hsMatrix44& to,
                                         float seconds, float smoothing)
    {
        if (smoothing == 0.f)
            return to;
        const float angle = PoseAngle(from, to);
        float rotationWeight = -std::expm1(-seconds / smoothing);
        if (angle > 0.f)
            rotationWeight = std::min<float>(rotationWeight, kAnimatedHeadMaxAngularSpeed * seconds / angle);
        auto pose = BlendPose(from, to, rotationWeight);
        const float positionWeight = -std::expm1(-seconds / (.48f * smoothing));
        const auto position = from.GetTranslate() + (to.GetTranslate() - from.GetTranslate()) * positionWeight;
        pose.SetTranslate(&position);
        return pose;
    }

    void ResetAnimatedView()
    {
        fAnimatedTrackingOrigin.reset();
        fRenderedHeadOffset.reset();
        fFilteredAnimatedHead.reset();
        fHeadTransitionFrom.reset();
        fLastAnimatedHeadUpdate.reset();
    }

    void UpdateAnimatedView(XrTime time)
    {
        auto* camera = plVirtualCam1::Instance();
        if (!fStereo || !fWantsFirstPerson || !fLocalAvatar || IsLinkTransition() ||
            UsesAuthoredSceneView() || (camera && camera->HasVRAuthoredView())) {
            ResetAnimatedView();
            return;
        }
        const auto* avatar = fLocalAvatar->GetTarget(0);
        const auto* head = fLocalAvatar->FindBone(plAvBrainHuman::Head);
        const auto* bodyCoords = avatar ? avatar->GetCoordinateInterface() : nullptr;
        const auto* headCoords = head ? head->GetCoordinateInterface() : nullptr;
        if (!bodyCoords || !headCoords) {
            ResetAnimatedView();
            return;
        }

        const auto* regular = camera && camera->GetFirstPersonTrackingOrigin() ? &*camera->GetFirstPersonTrackingOrigin() : nullptr;
        const bool avatarActivity = ShouldFollowAvatarAnimation();
        const bool animate = avatarActivity && cyMisc::fVRSettings.fFollowAnimations;
        const bool keepView = camera && ShouldKeepAvatarView(*camera);
        const auto headPose = RigidPose(*headCoords);
        const auto bodyPose = RigidPose(*bodyCoords);
        if ((animate && IsSwimming()) || (keepView && !animate && !fBodyToEye)) {
            // The avatar supplies the position and facing when the ordinary
            // first-person camera is unavailable. Keep the horizon level.
            const hsPoint3 eye = fBodyToEye ? (bodyPose * *fBodyToEye).GetTranslate() : headPose.GetTranslate();
            hsVector3 forward = bodyCoords->GetLocalToWorld().GetAxis(hsMatrix44::kView);
            forward.fZ = 0.f;
            if (forward.MagnitudeSquared() > .01f) {
                const hsPoint3 lookAt = eye + forward;
                const hsVector3 up(0.f, 0.f, 1.f);
                hsMatrix44 worldToEye;
                worldToEye.MakeCamera(&eye, &lookAt, &up);
                ResetAnimatedView();
                fAnimatedTrackingOrigin.emplace();
                worldToEye.GetInverse(&*fAnimatedTrackingOrigin);
                return;
            }
        }
        if (!avatarActivity && !fRenderedHeadOffset && regular) {
            // The idle camera gives us the eye offset in the authored skeleton's
            // head axes, which differ from the axes of the headset camera.
            hsMatrix44 inverseHead, inverseBody;
            headPose.GetInverse(&inverseHead);
            bodyPose.GetInverse(&inverseBody);
            fHeadToEye = inverseHead * *regular;
            fBodyToEye = inverseBody * *regular;
        }
        if (!fHeadToEye || !fBodyToEye || (!avatarActivity && !keepView && !fRenderedHeadOffset)) {
            ResetAnimatedView();
            return;
        }
        const auto elapsed = std::clamp<XrDuration>(time - fLastAnimatedHeadUpdate.value_or(time), 0, 100'000'000);
        fLastAnimatedHeadUpdate = time;
        const float seconds = static_cast<float>(elapsed) * 1e-9f;
        const hsMatrix44 neutral = !avatarActivity && regular ? *regular : bodyPose * *fBodyToEye;
        if (!animate && !fRenderedHeadOffset) {
            fAnimatedTrackingOrigin = neutral;
            return;
        }

        // Filter the head's offset, while allowing the avatar to travel with a
        // carrier without the camera trailing behind it.
        const auto bodyPosition = bodyPose.GetTranslate();
        const auto neutralOffset = neutral.GetTranslate() - bodyPosition;
        auto neutralPose = neutral;
        neutralPose.SetTranslate(&neutralOffset);
        if (animate != fFilteredAnimatedHead.has_value()) {
            // Start from the pose actually displayed, including when an
            // interaction starts again before the previous blend has finished.
            fHeadTransitionFrom = fRenderedHeadOffset.value_or(neutralPose);
            fHeadTransitionStart = time;
            fFilteredAnimatedHead = animate ? fHeadTransitionFrom : std::nullopt;
        }

        auto target = neutralPose;
        if (animate) {
            auto animatedEye = headPose * *fHeadToEye;
            const auto animatedOffset = animatedEye.GetTranslate() - bodyPosition;
            animatedEye.SetTranslate(&animatedOffset);
            const float smoothing = cyMisc::fVRSettings.fInteractionSmoothingMs * .001f;
            fFilteredAnimatedHead = SmoothAnimatedHead(*fFilteredAnimatedHead, animatedEye, seconds, smoothing);
            target = *fFilteredAnimatedHead;
        }
        if (fHeadTransitionFrom) {
            const float duration = cyMisc::fVRSettings.fCameraTransitionMs * 1e6f;
            const float t = std::clamp(static_cast<float>(time - fHeadTransitionStart) / duration, 0.f, 1.f);
            if (t < 1.f) {
                const float weight = t * t * t * (t * (6.f * t - 15.f) + 10.f);
                target = BlendPose(*fHeadTransitionFrom, target, weight);
            } else {
                fHeadTransitionFrom.reset();
            }
        }
        if (!animate && !fHeadTransitionFrom) {
            ResetAnimatedView();
            if (keepView || avatarActivity)
                fAnimatedTrackingOrigin = neutral;
            return;
        }

        const bool chair = GetChairBrain() != nullptr;
        if (chair) {
            // Keep body facing and horizontal position steady in chairs.
            auto offset = neutralOffset;
            offset.fZ = target.GetTranslate().fZ;
            target = neutralPose;
            target.SetTranslate(&offset);
        }
        fRenderedHeadOffset = target;
        fAnimatedTrackingOrigin = target;
        const auto position = bodyPosition + target.GetTranslate();
        fAnimatedTrackingOrigin->SetTranslate(&position);
    }

    void ResetHandPoses()
    {
        fHandPoses = {};
        fHandsFollowAnimation = false;
        fHandBlendStart.reset();
    }

    void UpdateHandPoses(XrTime displayTime)
    {
        const auto* origin = GetTrackingOrigin();
        if (!origin || !fLocalAvatar || IsLinkTransition()) {
            ResetHandPoses();
            return;
        }
        const bool teleportSwimming = cyMisc::fVRSettings.fTeleportMovement && IsSwimming();
        const bool animate = ShouldFollowAvatarAnimation() && !CanAimWhileSeated() && !teleportSwimming;
        if (animate != fHandsFollowAnimation) {
            fHandsFollowAnimation = animate;
            fHandBlendStart = displayTime;
            // The task may already have released its skeleton pose this frame.
            for (auto& pose : fHandPoses)
                pose.fBlendFrom = pose.fWrist;
            hsStatusMessage(animate ? "OpenXR stereo: blending hands to avatar animation."
                                    : "OpenXR stereo: blending hands to controller tracking.");
        }

        float weight = 1.f;
        if (fHandBlendStart) {
            const auto elapsed = std::clamp<XrDuration>(displayTime - *fHandBlendStart, 0, kHandBlendDuration);
            const float t = static_cast<float>(elapsed) / kHandBlendDuration;
            weight = t * t * (3.f - 2.f * t);
            if (elapsed == kHandBlendDuration)
                fHandBlendStart.reset();
        }

        for (size_t hand = 0; hand < fHandPoses.size(); ++hand) {
            auto& pose = fHandPoses[hand];
            hsMatrix44 animated;
            if ((!animate && !fGripTransforms[hand]) || !GetAnimatedWrist(hand, animated)) {
                pose = {};
                if (animate)
                    pose.fDelta = hsMatrix44::IdentityMatrix();
                continue;
            }

            hsMatrix44 target = animated;
            if (!animate) {
                target = MarkerTransform(*origin * *fGripTransforms[hand]);
                // Roll each wrist around the fingers so the palms face inward
                // when the controller grips are upright.
                const float roll = hand == 0 ? 1.f : -1.f;
                for (size_t row = 0; row < 3; ++row) {
                    const float across = target.fMap[row][0];
                    target.fMap[row][0] = roll * target.fMap[row][2];
                    target.fMap[row][2] = -roll * across;
                }
                // Controller grip is at the palm, slightly ahead of the wrist.
                const auto wrist = target * hsPoint3(0.f, -0.13f, 0.f);
                target.SetTranslate(&wrist);
            }
            if (weight < 1.f && pose.fBlendFrom) {
                pose.fWrist = BlendPose(*pose.fBlendFrom, target, weight);
            } else {
                pose.fWrist = target;
                pose.fBlendFrom.reset();
                if (animate) {
                    pose.fDelta = hsMatrix44::IdentityMatrix();
                    continue;
                }
            }
            hsMatrix44 worldToAnimated;
            animated.GetInverse(&worldToAnimated);
            pose.fDelta = *pose.fWrist * worldToAnimated;
        }
    }

    bool DrawWornHandItem(const plClothingItem& item, const hsMatrix44& handDelta)
    {
        for (uint8_t lod = 0; lod < plClothingItem::kMaxNumLODLevels; ++lod) {
            const auto* part = fLocalAvatar->GetClothingSO(lod);
            const auto* mesh = item.fMeshes[lod];
            if (!part || !mesh)
                continue;
            const auto* draw = plInstanceDrawInterface::ConvertNoRef(part->GetDrawInterface());
            if (!draw || !draw->GetInstanceDrawable())
                continue;
            const auto meshIndex = draw->GetSharedMeshIndex(mesh);
            if (meshIndex < 0)
                continue;
            const auto spanIndex = draw->GetDrawableMeshIndex(static_cast<size_t>(meshIndex));
            if (spanIndex == uint32_t(-1))
                continue;
            auto* drawable = draw->GetInstanceDrawable();
            const auto& spans = drawable->GetDISpans(spanIndex);
            if (!spans.IsMatrixOnly() && fStereo->DrawAvatarHand(drawable, spans, handDelta))
                return true;
        }
        return false;
    }

    bool DrawEquippedHand(size_t hand, const hsMatrix44& handDelta)
    {
        const auto* outfit = fLocalAvatar ? fLocalAvatar->GetClothingOutfit() : nullptr;
        if (!outfit)
            return UseHandMarker(hand, "outfit unavailable");
        if (!fOutfitReady)
            return UseHandMarker(hand, "outfit atlas unavailable");
        const bool left = hand == 0;
        const uint8_t type = left ? plClothingMgr::kTypeLeftHand : plClothingMgr::kTypeRightHand;
        const auto& items = outfit->GetItemList();
        const auto equipped = std::find_if(items.cbegin(), items.cend(), [type](const auto* item) {
            return item->fType == type;
        });
        if (equipped == items.cend())
            return UseHandMarker(hand, "no equipped hand item");
        const auto* item = *equipped;
        if (!DrawWornHandItem(*item, handDelta))
            return UseHandMarker(hand, "equipped mesh could not be drawn");
        fHandFallback[hand] = nullptr;
        if (fLoggedHands[hand] != item->GetName()) {
            hsStatusMessageF("OpenXR stereo: drew equipped {} hand {}.", left ? "left" : "right", item->GetName());
            fLoggedHands[hand] = item->GetName();
        }
        if (left) {
            // These are the wearable items awarded by the KI acquisition script.
            const auto ki = std::find_if(items.cbegin(), items.cend(), [](const auto* accessory) {
                const auto name = accessory->GetName();
                return name == "FAccKI" || name == "MAccKI";
            });
            if (ki != items.cend() && DrawWornHandItem(**ki, handDelta) && !fLoggedWristKI) {
                hsStatusMessageF("OpenXR stereo: drew the equipped wrist KI {}.", (*ki)->GetName());
                fLoggedWristKI = true;
            }
        }
        return true;
    }

    void DrawControllers(plPipeline* pipeline)
    {
        if (IsLinkTransition())
            return;
        plVirtualCam1* camera = plVirtualCam1::Instance();
        const bool stereo = pipeline == fStereo.get();
        const auto* origin = stereo ? GetTrackingOrigin() :
            (camera && camera->GetFirstPersonTrackingOrigin() ? &*camera->GetFirstPersonTrackingOrigin() : nullptr);
        if (fAimBeam && (stereo || origin))
            DrawAimBeam(pipeline, *fAimBeam, fAimCanSelect);
        if (!origin)
            return;

        for (size_t hand = 0; hand < fMarkers.size(); ++hand) {
            if (stereo && fHandPoses[hand].fDelta && DrawEquippedHand(hand, *fHandPoses[hand].fDelta))
                continue;
            if (!fGripTransforms[hand] || (stereo && fHandsFollowAnimation))
                continue;

            const hsMatrix44 gripToWorld = MarkerTransform(*origin * *fGripTransforms[hand]);

            ControllerMarker& marker = fMarkers[hand];
            const bool left = hand == 0;
            if (!marker.fDrawable)
                CreateMarker(marker, left ? "OpenXRLeftMarker" : "OpenXRRightMarker",
                             left ? hsColorRGBA{ 1.f, 0.25f, 0.02f, 1.f }
                                  : hsColorRGBA{ 0.02f, 0.85f, 1.f, 1.f }, 0.2f, 0.5f, 0.16f);

            if (DrawMarker(pipeline, marker, gripToWorld) &&
                !marker.fDrawn) {
                hsStatusMessageF("OpenXR tracking: drew the {} controller marker.", left ? "left" : "right");
                marker.fDrawn = true;
            }
        }
    }

    void DrawAimBeam(plPipeline* pipeline, const hsMatrix44& transform, bool canSelect)
    {
        ControllerMarker& beam = fBeamMarkers[canSelect];
        if (!beam.fDrawable)
            CreateMarker(beam, canSelect ? "OpenXRActiveBeam" : "OpenXRAimBeam",
                         canSelect ? hsColorRGBA{ 0.12f, 1.f, 0.2f, 1.f }
                                   : hsColorRGBA{ 0.02f, 0.85f, 1.f, 1.f }, 0.025f, 1.f, 0.025f);
        DrawMarker(pipeline, beam, transform);
    }

    static hsMatrix44 LocalPose(const XrPosef& pose)
    {
        hsMatrix44 transform;
        CameraRotation(pose.orientation).MakeMatrix(&transform);
        const hsVector3 position = CameraPosition(pose.position);
        transform.SetTranslate(&position);
        return transform;
    }

    void UpdatePanelViewBounds(const XrPosef& head, const std::vector<XrView>& views)
    {
        hsMatrix44 localToHead;
        LocalPose(head).GetInverse(&localToHead);
        const float toPanelX = .5f / (kDisplayDistance * kScreenHalfWidth);
        const float toPanelY = toPanelX * plVirtualCam1::GetAspectRatio();
        std::optional<std::array<float, 4>> sharedBounds;
        for (const auto& view : views) {
            const auto eyeToHead = localToHead * LocalPose(view.pose);
            const auto eye = eyeToHead.GetTranslate();
            const auto project = [&](float horizontal, float vertical) -> std::optional<hsPoint3> {
                const auto direction = eyeToHead * hsVector3(std::tan(horizontal), std::tan(vertical), 1.f);
                if (direction.fZ <= 0.f || eye.fZ >= kDisplayDistance)
                    return std::nullopt;
                const auto hit = eye + direction * ((kDisplayDistance - eye.fZ) / direction.fZ);
                return hsPoint3(.5f + hit.fX * toPanelX, .5f - hit.fY * toPanelY, 0.f);
            };
            const auto topLeft = project(view.fov.angleLeft, view.fov.angleUp);
            const auto topRight = project(view.fov.angleRight, view.fov.angleUp);
            const auto bottomLeft = project(view.fov.angleLeft, view.fov.angleDown);
            const auto bottomRight = project(view.fov.angleRight, view.fov.angleDown);
            if (!topLeft || !topRight || !bottomLeft || !bottomRight)
                return;

            // Fit a rectangle inside both eyes' projections of the head-locked plane.
            const std::array bounds{ std::max(topLeft->fX, bottomLeft->fX),
                                     std::min(topRight->fX, bottomRight->fX),
                                     std::max(topLeft->fY, topRight->fY),
                                     std::min(bottomLeft->fY, bottomRight->fY) };
            if (!sharedBounds) {
                sharedBounds = bounds;
            } else {
                auto& shared = *sharedBounds;
                shared = { std::max(shared[0], bounds[0]), std::min(shared[1], bounds[1]),
                           std::max(shared[2], bounds[2]), std::min(shared[3], bounds[3]) };
            }
        }
        if (sharedBounds) {
            auto& bounds = *sharedBounds;
            const float insetX = .04f * (bounds[1] - bounds[0]);
            const float insetY = .04f * (bounds[3] - bounds[2]);
            if (insetX > 0.f && insetY > 0.f)
                fPanelViewBounds = { bounds[0] + insetX, bounds[1] - insetX,
                                      bounds[2] + insetY, bounds[3] - insetY };
        }
    }

    void LogHeadingSample(const XrPosef& head, const hsMatrix44& headToWorld)
    {
        const auto* avatar = fLocalAvatar ? fLocalAvatar->GetTarget(0) : nullptr;
        const auto* coords = avatar ? avatar->GetCoordinateInterface() : nullptr;
        if (!coords || !fTrackingCenter)
            return;

        const hsVector3 ahead(0.f, 0.f, 1.f);
        const hsVector3 rawForward = LocalPose(head) * ahead;
        const float rawYaw = std::atan2(rawForward.fX, rawForward.fZ);
        if (fLastHeadingSample && std::abs(std::remainder(rawYaw - *fLastHeadingSample, 6.2831853f)) < 0.35f)
            return;
        fLastHeadingSample = rawYaw;

        const hsVector3 bodyForward = coords->GetLocalToWorld().GetAxis(hsMatrix44::kView);
        const hsVector3 viewForward = headToWorld * ahead;
        const hsVector3 compensated = fTrackingYawInverse * rawForward;
        hsStatusMessageF("OpenXR heading: headset {.3f}, tracking offset {.3f}, avatar {.3f}, view {.3f} rad.",
                         rawYaw, std::atan2(compensated.fX, compensated.fZ),
                         std::atan2(bodyForward.fX, -bodyForward.fY), std::atan2(viewForward.fX, -viewForward.fY));
    }

    std::optional<hsMatrix44> StereoOrigin(const plPipeline& desktop, XrTime displayTime)
    {
        const auto* camera = plVirtualCam1::Instance();
        const bool authoredView = camera && camera->HasVRAuthoredView();
        if (std::exchange(fUsingAuthoredView, authoredView) != authoredView) {
            fStereoReference.reset();
            hsStatusMessage(authoredView ? "OpenXR stereo: using the authored scene camera."
                                         : "OpenXR stereo: released the authored scene camera.");
        }
        if (const auto* firstPerson = GetTrackingOrigin(); firstPerson && fTrackingCenter) {
            fStereoReference.reset();
            hsMatrix44 trackingToCamera = fTrackingYawInverse;
            hsVector3 origin = fTrackingYawInverse * (fRoomScaleViewOffset - *fTrackingCenter);
            origin.fY += cyMisc::fVRSettings.fSeatedHeightCm * (.01f * kPlasmaUnitsPerMeter);
            trackingToCamera.SetTranslate(&origin);
            return *firstPerson * trackingToCamera;
        }

        // Scripted and third-person cameras provide the initial viewing point.
        // The headset moves both eyes around that point until the next recenter.
        if (!fStereoReference) {
            XrPosef head;
            if (!LocateTrackedPose(fHeadSpace, fLocalSpace, displayTime, head))
                return std::nullopt;
            fStereoReference.emplace();
            LocalPose(head).GetInverse(&*fStereoReference);
        }
        return desktop.GetCameraToWorld() * *fStereoReference;
    }

    void AddOverlay(plRenderRequest* request)
    {
        if (!fStereo || !fPendingFrame || !request->GetPageTreeMgr() || request->GetRenderTarget() ||
            request->GetAck() || !(request->GetRenderState() & plPipeline::kRenderClearDepth))
            return;

        using Presentation = pfGUIDialogMod::Presentation;
        if (const auto* gui = pfGameGUIMgr::GetInstance()) {
            for (auto* dialog = gui->GetActiveDialogs(); dialog; dialog = dialog->GetNext()) {
                const auto presentation = dialog->GetPresentation();
                if (presentation != Presentation::Hidden && presentation != Presentation::PanelCompanion)
                    continue;
                const auto* render = dialog->GetRenderMod();
                if (render && render->GetPageMgr() == request->GetPageTreeMgr() &&
                    (presentation == Presentation::Hidden || !GetPresentedDialog(Presentation::AvatarPanel)))
                    return;
            }
        }
        fOverlays.emplace_back(request);
    }

    void AddRenderTexture(plRenderRequest* request)
    {
        if (fStereo && fPendingFrame && plDX11Pipeline::SupportsRenderTexture(*request))
            fRenderTextures.emplace_back(request);
    }

    static hsVector3 SettingsPanelScale(float aspect)
    {
        const float height = plOpenXRSettingsPanel::kHeightInMenu * std::min(1.f, aspect);
        return hsVector3(height / aspect, height, 1.f);
    }

    static hsMatrix44 ScreenProjection(const plViewTransform& eyeView, const hsMatrix44& displayOrigin,
                                       float aspect)
    {
        hsMatrix44 displayToOrigin;
        displayToOrigin.Reset();
        displayToOrigin.fMap[0][0] = kDisplayDistance * kScreenHalfWidth;
        displayToOrigin.fMap[1][1] = displayToOrigin.fMap[0][0] / aspect;
        displayToOrigin.fMap[2][2] = 0.f;
        displayToOrigin.fMap[2][3] = kDisplayDistance;
        displayToOrigin.NotIdentity();
        return eyeView.GetWorldToNDC() * displayOrigin * displayToOrigin;
    }

    const plPageTreeMgr* CapturePuzzleView(plPageTreeMgr& pages, const plPipeline& desktop,
                                          ID3D11RenderTargetView* formatSource)
    {
        const auto* puzzle = GetPuzzleDialog();
        const auto* render = puzzle ? puzzle->GetRenderMod() : nullptr;
        const auto* puzzlePages = render ? render->GetPageMgr() : nullptr;
        if (!puzzlePages || !fMenuAnchor) {
            fLoggedPuzzle.clear();
            return nullptr;
        }
        const auto request = std::find_if(fOverlays.begin(), fOverlays.end(), [puzzlePages](const auto& overlay) {
            return overlay->GetPageTreeMgr() == puzzlePages;
        });
        if (request == fOverlays.end() || !fStereo->BeginPuzzleView(formatSource, desktop))
            return nullptr;
        pages.Render(fStereo.get());
        // The original GUI camera is already framed for this image.
        fStereo->DrawOverlay(**request, &hsMatrix44::IdentityMatrix());
        fStereo->EndPuzzleView();
        if (fLoggedPuzzle != puzzle->GetName()) {
            fLoggedPuzzle = puzzle->GetName();
            hsStatusMessageF("OpenXR stereo: showing authored puzzle view {}.", fLoggedPuzzle);
        }
        return puzzlePages;
    }

    void DrawOverlays(plPipeline& desktop, const plViewTransform& eyeView, const hsMatrix44& origin,
                      const std::optional<hsMatrix44>& headToWorld, const plPageTreeMgr* capturedPages)
    {
        std::optional<hsMatrix44> displayProjection;
        const bool menu = UsesAnchoredMenu();
        const bool cursorVisible = HasScreenCursor();
        const float aspect = plVirtualCam1::GetAspectRatio();
        const auto* nexus = !fNexusSurface.empty() ? GetWorldPanelDialog() : nullptr;
        const auto* nexusPages = nexus && nexus->GetRenderMod() ? nexus->GetRenderMod()->GetPageMgr() : nullptr;
        if (nexusPages) {
            fNexusTrackingToWorld = origin;
            for (const auto& overlay : fOverlays) {
                if (overlay->GetPageTreeMgr() == nexusPages)
                    fStereo->DrawOverlay(*overlay, nullptr);
            }
        }
        const bool standalone = GetStandalonePanel() != nullptr;
        const auto displayOrigin = menu && !standalone && fMenuAnchor
            ? std::optional(origin * *fMenuAnchor) : headToWorld;
        if (displayOrigin && (!fOverlays.empty() || (cursorVisible && menu))) {
            const auto baseProjection = ScreenProjection(eyeView, *displayOrigin, aspect);
            displayProjection = baseProjection;
            std::vector<std::pair<const plPageTreeMgr*, hsMatrix44>> panelProjections;
            if (standalone) {
                const auto* gui = pfGameGUIMgr::GetInstance();
                for (auto* panel = gui->GetActiveDialogs(); panel; panel = panel->GetNext()) {
                    if (panel->GetPresentation() != pfGUIDialogMod::Presentation::IndependentPanel ||
                        !panel->GetRenderMod())
                        continue;
                    const float scale = StandalonePanelScale(*panel);
                    const auto offset = StandalonePanelOffset(StandalonePanelBounds(*panel), scale, *panel);
                    hsMatrix44 shift;
                    const hsVector3 clipOffset(2.f * offset.fX * scale, -2.f * offset.fY * scale, 0.f);
                    const hsVector3 clipScale(scale, scale, 1.f);
                    shift.MakeScaleMat(&clipScale);
                    shift.SetTranslate(&clipOffset);
                    panelProjections.emplace_back(panel->GetRenderMod()->GetPageMgr(), baseProjection * shift);
                }
            }
            for (const auto& overlay : fOverlays) {
                const auto* overlayPages = overlay->GetPageTreeMgr();
                if (overlayPages == nexusPages || overlayPages == capturedPages)
                    continue;
                const auto projection = std::find_if(panelProjections.begin(), panelProjections.end(),
                    [overlayPages](const auto& entry) { return entry.first == overlayPages; });
                fStereo->DrawOverlay(*overlay, projection == panelProjections.end() ? &baseProjection : &projection->second);
            }
            if (cyMisc::fVRSettings.fPanelOpen) {
                const auto scale = SettingsPanelScale(aspect);
                hsMatrix44 panelTransform;
                panelTransform.MakeScaleMat(&scale);
                fStereo->DrawMenuImage(fSettingsPanel.GetImage(), baseProjection * panelTransform);
            }
        }

        plMouseDevice* mouse = plMouseDevice::Instance();
        const bool settingsOpen = cyMisc::fVRSettings.fPanelOpen;
        const auto& projectedCursor = settingsOpen ? fSettingsCursor : fStandaloneCursor;
        if (!cursorVisible || ((settingsOpen || standalone) ? !projectedCursor : !mouse) || IsLinkTransition())
            return;

        const float x = projectedCursor ? projectedCursor->fX : std::clamp(mouse->GetCursorX(), 0.f, 1.f);
        const float y = projectedCursor ? projectedCursor->fY : std::clamp(mouse->GetCursorY(), 0.f, 1.f);
        hsMatrix44 cursorToClip;
        if (nexusPages && GetNexusPointerDialog()) {
            if (fNexusAimBeam)
                DrawAimBeam(fStereo.get(), *fNexusAimBeam, fNexusAimCanSelect);
            if (!fNexusCursor)
                return;
            auto cursorToWorld = eyeView.GetCameraToWorld();
            constexpr float kCursorHalfSize = 0.055f;
            for (size_t row = 0; row < 3; ++row) {
                cursorToWorld.fMap[row][0] *= kCursorHalfSize;
                cursorToWorld.fMap[row][1] *= kCursorHalfSize;
            }
            cursorToWorld.SetTranslate(&*fNexusCursor);
            cursorToClip = eyeView.GetWorldToNDC() * cursorToWorld;
        } else if (menu) {
            if (!displayProjection)
                return;
            hsMatrix44 cursorToDisplay;
            cursorToDisplay.Reset();
            cursorToDisplay.fMap[0][0] = 0.022f;
            cursorToDisplay.fMap[1][1] = 0.022f * aspect;
            const hsPoint3 cursorPosition(2.f * x - 1.f, 1.f - 2.f * y, 0.f);
            cursorToDisplay.SetTranslate(&cursorPosition);
            cursorToClip = *displayProjection * cursorToDisplay;
        } else {
            hsPoint3 point;
            const auto* scene = plSceneInputInterface::GetInstance();
            if (!scene || !scene->GetScreenCursorHit(point)) {
                int32_t screenX = static_cast<int32_t>(x * desktop.Width());
                int32_t screenY = static_cast<int32_t>(y * desktop.Height());
                desktop.ScreenToWorldPoint(1, 0, &screenX, &screenY, 8.f, 0, &point);
            }
            const hsPoint3 viewPosition = desktop.GetViewPositionWorld();
            const float scale = std::max(1.f, hsVector3(&point, &viewPosition).Magnitude()) * 0.017f;
            hsMatrix44 cursorToWorld = desktop.GetCameraToWorld();
            for (size_t row = 0; row < 3; ++row) {
                cursorToWorld.fMap[row][0] *= scale;
                cursorToWorld.fMap[row][1] *= scale;
            }
            cursorToWorld.SetTranslate(&point);
            cursorToClip = eyeView.GetWorldToNDC() * cursorToWorld;
        }

        const bool pressed = settingsOpen ? fPointerTrigger == true : fScreenPointerDown || fStandalonePointerDown;
        fStereo->DrawCursor(cursorToClip, pressed, settingsOpen);
        bool& logged = menu ? fLoggedMenuCursor : fLoggedWorldCursor;
        if (!logged) {
            hsStatusMessageF("OpenXR stereo: drew the {} cursor.", menu ? "menu" : "scripted view");
            logged = true;
        }
    }

    uint32_t DrawEye(plPageTreeMgr& pages, plPipeline& desktop, const hsMatrix44& origin,
                     const std::optional<hsMatrix44>& headToWorld, const XrView& eye,
                     ID3D11RenderTargetView* target, uint32_t width, uint32_t height, float fadeOpacity,
                     const plPageTreeMgr* capturedPages)
    {
        plViewTransform view;
        view.SetScreenSize(static_cast<uint16_t>(width), static_cast<uint16_t>(height));
        view.SetViewPort(0.f, 0.f, 1.f, 1.f);
        const float nearPlane = std::max(0.05f, desktop.GetViewTransform().GetHither());
        view.SetDepth(nearPlane, std::max(nearPlane + 1.f, desktop.GetViewTransform().GetYon()));
        // Plasma's asymmetric projection stores the opposite signed slope at each bound.
        view.SetWidths(-std::tan(eye.fov.angleRight), -std::tan(eye.fov.angleLeft));
        view.SetHeights(-std::tan(eye.fov.angleUp), -std::tan(eye.fov.angleDown));
        const auto& eyeOrigin = capturedPages ? hsMatrix44::IdentityMatrix() : origin;
        const hsMatrix44 cameraToWorld = eyeOrigin * LocalPose(eye.pose);
        hsMatrix44 worldToCamera;
        cameraToWorld.GetInverse(&worldToCamera);
        view.SetCameraTransform(worldToCamera, cameraToWorld);

        fStereo->BeginView(target, view, desktop);
        if (capturedPages) {
            fStereo->DrawScreenFade(1.f);
            fStereo->DrawPuzzleView(ScreenProjection(view, *fMenuAnchor, plVirtualCam1::GetAspectRatio()));
        } else {
            pages.Render(fStereo.get());
        }
        const uint32_t sceneDraws = fStereo->GetDrawCount();
        if (!capturedPages) {
            if (fTeleportGuide && !HasBlockingMenu() && !IsLinkTransition()) {
                auto* controller = GetLocalController();
                if (controller && controller->GetSubworld() == fTeleportGuide->fSubworld) {
                    const auto* subworld = controller->GetSubworldCI();
                    const auto& simToWorld = subworld ? subworld->GetLocalToWorld() : hsMatrix44::IdentityMatrix();
                    const auto& guide = *fTeleportGuide;
                    const auto* surface = guide.fDestination && guide.fSurface ? &*guide.fSurface : nullptr;
                    if (guide.fTransition && guide.fTransition->fDestination && guide.fTransition->fSurface && !guide.fDropDestination)
                        surface = &*guide.fTransition->fSurface;
                    auto warning = guide.fDropDestination;
                    if (warning)
                        warning->fZ = guide.fArc.front().fZ;
                    fStereo->DrawTeleportGuide(guide.fArc, simToWorld, surface ? &surface->Point : nullptr,
                                               surface ? &surface->Normal : nullptr, warning ? &*warning : nullptr,
                                               guide.fLadder ? &guide.fLadder->fAimPoint : nullptr,
                                               guide.fSwim ? &guide.fSwim->fMarker : nullptr,
                                               guide.fSwim && guide.fSwim->fWater);
                }
            }
            fStereo->DrawMotionVignette(fMotionVignette * .82f);
            DrawControllers(fStereo.get());
            if (fPanelAimBeam && headToWorld && !IsLinkTransition() && GetStandalonePanel())
                DrawAimBeam(fStereo.get(), *headToWorld * *fPanelAimBeam, true);
        }
        DrawOverlays(desktop, view, eyeOrigin, headToWorld, capturedPages);
        fStereo->DrawScreenFade(fadeOpacity);
        fStereo->EndView(target);
        return sceneDraws;
    }

    bool RenderProjectionViews(XrTime displayTime, plPageTreeMgr* pages, plPipeline* desktop,
                               std::vector<XrCompositionLayerProjectionView>& projectionViews,
                               std::array<uint32_t, 2>& eyeDraws, bool loading)
    {
        std::vector<XrView> views(fViewConfig.size(), XrView{ XR_TYPE_VIEW });
        XrViewLocateInfo locateInfo{ XR_TYPE_VIEW_LOCATE_INFO };
        locateInfo.viewConfigurationType = fViewType;
        locateInfo.displayTime = displayTime;
        locateInfo.space = fLocalSpace;
        XrViewState viewState{ XR_TYPE_VIEW_STATE };
        uint32_t viewCount = 0;
        XrResult result = xrLocateViews(fSession, &locateInfo, &viewState,
            static_cast<uint32_t>(views.size()), &viewCount, views.data());
        if (XR_FAILED(result) || viewCount != views.size()) {
            LogXrFailure("xrLocateViews", result);
            return false;
        }
        constexpr XrViewStateFlags kValidView = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
        if ((viewState.viewStateFlags & kValidView) != kValidView)
            return false;

        std::optional<hsMatrix44> origin;
        std::optional<hsMatrix44> headToWorld;
        plMipmap* loadingImage = nullptr;
        float loadingProgress = -1.f;
        if (loading && fStereo && desktop) {
            if (!fLoadingAnchor) {
                XrPosef head;
                if (LocateTrackedPose(fHeadSpace, fLocalSpace, displayTime, head))
                    fLoadingAnchor = LocalPose(head);
            }
            const auto* progress = plProgressMgr::GetInstance();
            if (const auto count = progress->NumLoadingFrames()) {
                const auto frame = static_cast<uint64_t>(displayTime / 30'000'000) % count;
                loadingImage = plClientResMgr::Instance().getResource(plProgressMgr::GetLoadingFrameID(frame));
            }
            for (auto* operation = progress->GetOperations(); operation; operation = operation->GetNext()) {
                if (operation->GetMax() > 0.f) {
                    loadingProgress = std::clamp(operation->GetProgress() / operation->GetMax(), 0.f, 1.f);
                    break;
                }
            }
        } else if (fStereo && pages && desktop && !pages->Empty()) {
            origin = StereoOrigin(*desktop, displayTime);
            if (!origin)
                return false;
            XrPosef head;
            if (LocateTrackedPose(fHeadSpace, fLocalSpace, displayTime, head)) {
                headToWorld = *origin * LocalPose(head);
                LogHeadingSample(head, *headToWorld);
                if (GetStandalonePanel())
                    UpdatePanelViewBounds(head, views);
            }
        } else {
            fStereoReference.reset();
        }

        XrSwapchainImageAcquireInfo acquireInfo{ XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
        uint32_t imageIndex = 0;
        result = xrAcquireSwapchainImage(fSwapchain, &acquireInfo, &imageIndex);
        if (XR_FAILED(result)) {
            LogXrFailure("xrAcquireSwapchainImage", result);
            return false;
        }
        XrSwapchainImageWaitInfo waitInfo{ XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO };
        waitInfo.timeout = XR_INFINITE_DURATION;
        result = xrWaitSwapchainImage(fSwapchain, &waitInfo);
        if (XR_FAILED(result)) {
            LogXrFailure("xrWaitSwapchainImage", result);
            XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
            xrReleaseSwapchainImage(fSwapchain, &releaseInfo);
            return false;
        }

        static constexpr float eyeColors[2][4] = {
            { 0.18f, 0.025f, 0.025f, 1.f },
            { 0.025f, 0.16f, 0.18f, 1.f }
        };
        static constexpr float black[4] = { 0.f, 0.f, 0.f, 1.f };
        const auto* transition = GetTransitionMgr();
        const float fadeOpacity = transition ? transition->GetScreenFadeOpacity() : 0.f;
        if (origin) {
            UpdateHandPoses(displayTime);
            if (fAnimatedTrackingOrigin && fLocalAvatar)
                fStereo->HideLocalAvatar(*fLocalAvatar);
            fOutfitReady = fStereo->PrepareAvatarOutfit(fLocalAvatar ? fLocalAvatar->GetClothingOutfit() : nullptr);
        } else {
            ResetHandPoses();
        }
        const auto* capturedPages = origin
            ? CapturePuzzleView(*pages, *desktop, fRenderTargets[imageIndex * views.size()].Get()) : nullptr;
        projectionViews.resize(views.size(),
            XrCompositionLayerProjectionView{ XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW });
        for (uint32_t view = 0; view < views.size(); ++view) {
            auto* target = fRenderTargets[imageIndex * views.size() + view].Get();
            const uint32_t width = fViewConfig[view].recommendedImageRectWidth;
            const uint32_t height = fViewConfig[view].recommendedImageRectHeight;
            if (loading && fStereo && desktop && fLoadingAnchor) {
                plViewTransform eyeView;
                eyeView.SetScreenSize(static_cast<uint16_t>(width), static_cast<uint16_t>(height));
                eyeView.SetViewPort(0.f, 0.f, 1.f, 1.f);
                eyeView.SetDepth(.05f, 100.f);
                eyeView.SetWidths(-std::tan(views[view].fov.angleRight), -std::tan(views[view].fov.angleLeft));
                eyeView.SetHeights(-std::tan(views[view].fov.angleUp), -std::tan(views[view].fov.angleDown));
                const auto eyeToLocal = LocalPose(views[view].pose);
                hsMatrix44 localToEye;
                eyeToLocal.GetInverse(&localToEye);
                eyeView.SetCameraTransform(localToEye, eyeToLocal);
                fStereo->BeginView(target, eyeView, *desktop);
                fStereo->DrawScreenFade(1.f);
                fStereo->DrawLoadingPanel(loadingImage, loadingProgress, ScreenProjection(eyeView, *fLoadingAnchor, 1.f));
                fStereo->EndView(target);
            } else if (origin) {
                eyeDraws[view] = DrawEye(*pages, *desktop, *origin, headToWorld, views[view], target,
                                        width, height, fadeOpacity, capturedPages);
            } else {
                fContext->ClearRenderTargetView(target, fStereo ? black : eyeColors[view % 2]);
            }
            projectionViews[view].pose = views[view].pose;
            projectionViews[view].fov = views[view].fov;
            projectionViews[view].subImage.swapchain = fSwapchain;
            projectionViews[view].subImage.imageRect.offset = { 0, 0 };
            projectionViews[view].subImage.imageRect.extent = {
                static_cast<int32_t>(width), static_cast<int32_t>(height)
            };
            projectionViews[view].subImage.imageArrayIndex = view;
        }

        XrSwapchainImageReleaseInfo releaseInfo{ XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
        result = xrReleaseSwapchainImage(fSwapchain, &releaseInfo);
        if (XR_FAILED(result)) {
            LogXrFailure("xrReleaseSwapchainImage", result);
            return false;
        }
        return true;
    }

    void PollEvents()
    {
        XrEventDataBuffer event{ XR_TYPE_EVENT_DATA_BUFFER };
        while (xrPollEvent(fInstance, &event) == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto* state = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
                if (state->session == fSession) {
                    fSessionState = state->state;
                    fFocused = state->state == XR_SESSION_STATE_FOCUSED;
                    hsStatusMessageF("OpenXR movement: session state {}.", static_cast<int>(state->state));
                    if (state->state == XR_SESSION_STATE_READY) {
                        XrSessionBeginInfo beginInfo{ XR_TYPE_SESSION_BEGIN_INFO };
                        beginInfo.primaryViewConfigurationType = fViewType;
                        XrResult result = xrBeginSession(fSession, &beginInfo);
                        if (XR_SUCCEEDED(result)) {
                            fSessionRunning = true;
                            hsStatusMessage("OpenXR movement: session started.");
                        } else {
                            LogXrFailure("xrBeginSession", result);
                        }
                    } else if (state->state == XR_SESSION_STATE_STOPPING) {
                        if (fSessionRunning)
                            xrEndSession(fSession);
                        fSessionRunning = false;
                        fFocused = false;
                        ApplyActions();
                    } else if (state->state == XR_SESSION_STATE_EXITING ||
                               state->state == XR_SESSION_STATE_LOSS_PENDING) {
                        fSessionRunning = false;
                        fFocused = false;
                        ApplyActions();
                    }
                }
            } else if (event.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
                const auto* change = reinterpret_cast<const XrEventDataReferenceSpaceChangePending*>(&event);
                if (change->session == fSession && change->referenceSpaceType == XR_REFERENCE_SPACE_TYPE_LOCAL)
                    fRecenterTime = change->changeTime;
            }
            event = { XR_TYPE_EVENT_DATA_BUFFER };
        }
    }

    void Update(bool loading = false)
    {
        FinishFrame(nullptr, nullptr);
        fRoomScaleHead.reset();
        fHeadTransform.reset();
        fGripTransforms = {};
        fAimTransform.reset();
        fTeleportAim.reset();
        fFixedAimTransform.reset();
        fSelectPressed = false;
        if (!fInitialized)
            return;
        PollEvents();
        if (!fSessionRunning)
            return;

        XrFrameWaitInfo waitInfo{ XR_TYPE_FRAME_WAIT_INFO };
        XrFrameState frameState{ XR_TYPE_FRAME_STATE };
        XrResult result = xrWaitFrame(fSession, &waitInfo, &frameState);
        if (XR_FAILED(result)) {
            LogXrFailure("xrWaitFrame", result);
            ReleaseControls();
            return;
        }
        XrFrameBeginInfo beginInfo{ XR_TYPE_FRAME_BEGIN_INFO };
        result = xrBeginFrame(fSession, &beginInfo);
        if (XR_FAILED(result)) {
            LogXrFailure("xrBeginFrame", result);
            ReleaseControls();
            return;
        }

        fPendingFrame = frameState;
        if (loading)
            return;
        if (cyMisc::fVRSettings.fRecenterRequested ||
            (fRecenterTime && frameState.predictedDisplayTime >= *fRecenterTime)) {
            fStereoReference.reset();
            ResetTrackingCenter();
            CancelTeleport();
            fMenuAnchor.reset();
            fNexusTrackingToWorld.reset();
            ResetHandPoses();
            fRecenterTime.reset();
            cyMisc::fVRSettings.fRecenterRequested = false;
        }
        const auto time = frameState.predictedDisplayTime;
        const auto elapsed = std::clamp<XrDuration>(time - fLastComfortFrame.value_or(time), 0, 50'000'000);
        fLastComfortFrame = time;
        const bool actionsSynced = ApplyActions(static_cast<float>(elapsed) * 1e-9f);
        SampleTracking(frameState.predictedDisplayTime, actionsSynced);
        UpdateMenuAnchor(frameState.predictedDisplayTime);
        UpdateScreenPointer(frameState.predictedDisplayTime, actionsSynced);
    }

    void DrawLoadingFrame(plPipeline& desktop)
    {
        if (!fStereo)
            return;
        if (!fPendingFrame)
            Update(true);
        FinishFrame(nullptr, &desktop, true);
    }

    void FinishFrame(plPageTreeMgr* pages, plPipeline* desktop, bool loading = false)
    {
        if (!fPendingFrame)
            return;

        const XrFrameState frameState = *fPendingFrame;
        fPendingFrame.reset();
        if (!loading)
            fLoadingAnchor.reset();
        if (fStereo && desktop && (pages || loading)) {
            fStereo->StartFrame();
            if (pages) {
                for (const auto& request : fRenderTextures)
                    fStereo->DrawRenderTexture(*request, *pages, *desktop);
            }
        }
        fRenderTextures.clear();
        std::vector<XrCompositionLayerProjectionView> projectionViews;
        std::array<uint32_t, 2> eyeDraws{};
        bool hasProjection = frameState.shouldRender == XR_TRUE &&
            RenderProjectionViews(frameState.predictedDisplayTime, pages, desktop, projectionViews, eyeDraws, loading);
        fOverlays.clear();

        XrCompositionLayerProjection projection{ XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        projection.space = fLocalSpace;
        projection.viewCount = static_cast<uint32_t>(projectionViews.size());
        projection.views = projectionViews.data();
        const XrCompositionLayerBaseHeader* layers[] = {
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)
        };
        XrFrameEndInfo endInfo{ XR_TYPE_FRAME_END_INFO };
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = fBlendMode;
        endInfo.layerCount = hasProjection ? 1u : 0u;
        endInfo.layers = hasProjection ? layers : nullptr;
        XrResult result = xrEndFrame(fSession, &endInfo);
        if (XR_FAILED(result)) {
            LogXrFailure("xrEndFrame", result);
            ReleaseControls();
            fHeadTransform.reset();
            fGripTransforms = {};
            fAimTransform.reset();
        } else if (hasProjection && eyeDraws[0] && eyeDraws[1]) {
            const plAgeLoader* loader = plAgeLoader::GetInstance();
            const ST::string age = loader ? loader->GetCurrAgeDesc().GetAgeName() : ST::string{};
            if (fLoggedStereoAge != age) {
                hsStatusMessageF("OpenXR stereo: submitted {} geometry ({} left, {} right draw calls).",
                                 age, eyeDraws[0], eyeDraws[1]);
                fLoggedStereoAge = age;
            }
        }
    }

    void ReleaseControls()
    {
        if (cyMisc::fVRSettings.fPanelOpen)
            fSettingsPanel.UpdatePointer(std::nullopt, false, false);
        ClearScreenPointer();
        fRunClick.reset();
        fViewClick.reset();
        fBookClick.reset();
        fKIClick.reset();
        fKIPictureClick.reset();
        fOptionsClick.reset();
        fPointerTrigger.reset();
        fPointerTriggerJumps = false;
        fSelectPressed = false;
        SetControl(B_CONTROL_MOVE_FORWARD, false, fForward);
        SetControl(B_CONTROL_MOVE_BACKWARD, false, fBackward);
        SetControl(B_CONTROL_STRAFE_LEFT, false, fStrafeLeft);
        SetControl(B_CONTROL_STRAFE_RIGHT, false, fStrafeRight);
        SetControl(B_CONTROL_ROTATE_LEFT, false, fTurnLeft);
        SetControl(B_CONTROL_ROTATE_RIGHT, false, fTurnRight);
        SetControl(B_CONTROL_EXIT_MODE, false, fExitViewControl);
        fExitMoveStickArmed = false;
        fExitTurnStickArmed = false;
        fTurnAfterViewExit = false;
        fSnapTurnArmed = false;
        fTeleportStick.reset();
        fTeleportAim.reset();
        CancelTeleport();
        fLastComfortFrame.reset();
        fMotionVignette = 0.f;
        SetControl(B_CONTROL_JUMP, false, fJump);
    }

    void Shutdown()
    {
        FinishFrame(nullptr, nullptr);
        ReleaseControls();
        if (plSceneInputInterface* scene = plSceneInputInterface::GetInstance())
            scene->ClearControllerAim();
        if (plVirtualCam1* camera = plVirtualCam1::Instance()) {
            camera->SetKeepFirstPersonForInteractions(false);
            camera->SetFirstPersonTracking(std::nullopt);
        }
        for (auto* markers : { &fMarkers, &fBeamMarkers }) {
            for (ControllerMarker& marker : *markers) {
                if (marker.fDrawable) {
                    marker.fDrawable->GetKey()->UnRefObject();
                    marker = {};
                }
            }
        }
        if (fSession != XR_NULL_HANDLE && fSessionRunning) {
            XrResult result = xrRequestExitSession(fSession);
            if (XR_FAILED(result))
                LogXrFailure("xrRequestExitSession", result);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            bool stopping = false;
            while (!stopping && std::chrono::steady_clock::now() < deadline) {
                XrEventDataBuffer event{ XR_TYPE_EVENT_DATA_BUFFER };
                while (xrPollEvent(fInstance, &event) == XR_SUCCESS) {
                    if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                        const auto* state = reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
                        if (state->session == fSession && state->state == XR_SESSION_STATE_STOPPING) {
                            result = xrEndSession(fSession);
                            if (XR_FAILED(result))
                                LogXrFailure("xrEndSession", result);
                            stopping = true;
                        }
                    }
                    event = { XR_TYPE_EVENT_DATA_BUFFER };
                }
                if (!stopping)
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            fSessionRunning = false;
        }
        fStereo.reset();
        fRenderTargets.clear();
        if (fSwapchain != XR_NULL_HANDLE) {
            xrDestroySwapchain(fSwapchain);
            fSwapchain = XR_NULL_HANDLE;
        }
        fSwapchainImages.clear();
        for (XrSpace& aimSpace : fAimSpaces) {
            if (aimSpace != XR_NULL_HANDLE) {
                xrDestroySpace(aimSpace);
                aimSpace = XR_NULL_HANDLE;
            }
        }
        for (XrSpace& gripSpace : fGripSpaces) {
            if (gripSpace != XR_NULL_HANDLE) {
                xrDestroySpace(gripSpace);
                gripSpace = XR_NULL_HANDLE;
            }
        }
        if (fHeadSpace != XR_NULL_HANDLE) {
            xrDestroySpace(fHeadSpace);
            fHeadSpace = XR_NULL_HANDLE;
        }
        if (fLocalSpace != XR_NULL_HANDLE) {
            xrDestroySpace(fLocalSpace);
            fLocalSpace = XR_NULL_HANDLE;
        }
        if (fGripAction != XR_NULL_HANDLE) {
            xrDestroyAction(fGripAction);
            fGripAction = XR_NULL_HANDLE;
        }
        if (fAimAction != XR_NULL_HANDLE) {
            xrDestroyAction(fAimAction);
            fAimAction = XR_NULL_HANDLE;
        }
        if (fRunClickAction != XR_NULL_HANDLE) {
            xrDestroyAction(fRunClickAction);
            fRunClickAction = XR_NULL_HANDLE;
        }
        if (fToggleViewAction != XR_NULL_HANDLE) {
            xrDestroyAction(fToggleViewAction);
            fToggleViewAction = XR_NULL_HANDLE;
        }
        if (fOpenBookAction != XR_NULL_HANDLE) {
            xrDestroyAction(fOpenBookAction);
            fOpenBookAction = XR_NULL_HANDLE;
        }
        if (fToggleKIAction != XR_NULL_HANDLE) {
            xrDestroyAction(fToggleKIAction);
            fToggleKIAction = XR_NULL_HANDLE;
        }
        if (fTakeKIPictureAction != XR_NULL_HANDLE) {
            xrDestroyAction(fTakeKIPictureAction);
            fTakeKIPictureAction = XR_NULL_HANDLE;
        }
        if (fOpenOptionsAction != XR_NULL_HANDLE) {
            xrDestroyAction(fOpenOptionsAction);
            fOpenOptionsAction = XR_NULL_HANDLE;
        }
        if (fTriggerClickAction != XR_NULL_HANDLE) {
            xrDestroyAction(fTriggerClickAction);
            fTriggerClickAction = XR_NULL_HANDLE;
        }
        if (fRightStickAction != XR_NULL_HANDLE) {
            xrDestroyAction(fRightStickAction);
            fRightStickAction = XR_NULL_HANDLE;
        }
        if (fLeftStickAction != XR_NULL_HANDLE) {
            xrDestroyAction(fLeftStickAction);
            fLeftStickAction = XR_NULL_HANDLE;
        }
        if (fActionSet != XR_NULL_HANDLE) {
            xrDestroyActionSet(fActionSet);
            fActionSet = XR_NULL_HANDLE;
        }
        if (fSession != XR_NULL_HANDLE) {
            xrDestroySession(fSession);
            fSession = XR_NULL_HANDLE;
        }
        if (fInstance != XR_NULL_HANDLE) {
            xrDestroyInstance(fInstance);
            fInstance = XR_NULL_HANDLE;
        }
        fDevice.Reset();
        fContext.Reset();
        fInitialized = false;
        fInitialViewSelected = false;
        fWantsFirstPerson = true;
        fFocused = false;
        fLocalAvatar = nullptr;
        fSessionState = XR_SESSION_STATE_UNKNOWN;
        ResetTrackingCenter();
        fRecenterTime.reset();
        fMenuAnchor.reset();
        fNexusSurface.clear();
        fNexusTrackingToWorld.reset();
        fNexusAimBeam.reset();
        fPanelAimBeam.reset();
        fNexusCursor.reset();
        fHeadTransform.reset();
        fHeadToEye.reset();
        fBodyToEye.reset();
        ResetAnimatedView();
        fGripTransforms = {};
        ResetHandPoses();
        fAimTransform.reset();
        fFixedAimTransform.reset();
        fAimBeam.reset();
        fPoseTracked = {};
    }
};

plOpenXRMovement::plOpenXRMovement()
    : fImpl(std::make_unique<Impl>())
{
}

plOpenXRMovement::~plOpenXRMovement()
{
    Shutdown();
}

bool plOpenXRMovement::Initialize()
{
    const bool initialized = fImpl->Initialize();
    cyMisc::fVRSettings.fActive = initialized && fImpl->fStereo != nullptr;
    if (cyMisc::fVRSettings.fActive)
        plOpenXRSettingsPanel::LoadSettings();
    return initialized;
}

void plOpenXRMovement::SetGraphicsQuality(int samples, int anisotropy)
{
    if (fImpl->fStereo)
        fImpl->fStereo->SetGraphicsQuality(samples, anisotropy);
}

void plOpenXRMovement::Update()
{
    fImpl->Update();
    fImpl->UpdateDesktopTracking();
}

void plOpenXRMovement::PrepareSimulation()
{
    fImpl->PrepareSimulation();
}

void plOpenXRMovement::FinishSimulation()
{
    fImpl->FinishSimulation();
}

void plOpenXRMovement::UpdateInteraction()
{
    fImpl->UpdateInteraction();
}

void plOpenXRMovement::HandleKIMessage(const pfKIMsg& message)
{
    fImpl->HandleKIMessage(message);
}

void plOpenXRMovement::AddOverlay(plRenderRequest* request)
{
    fImpl->AddOverlay(request);
}

void plOpenXRMovement::AddRenderTexture(plRenderRequest* request)
{
    fImpl->AddRenderTexture(request);
}

void plOpenXRMovement::FinishFrame(plPageTreeMgr* pages, plPipeline* desktop)
{
    fImpl->FinishFrame(pages, desktop);
}

void plOpenXRMovement::DrawLoadingFrame(plPipeline& desktop)
{
    fImpl->DrawLoadingFrame(desktop);
}

void plOpenXRMovement::DrawControllers(plPipeline* pipeline)
{
    fImpl->DrawControllers(pipeline);
}

void plOpenXRMovement::Shutdown()
{
    cyMisc::fVRSettings.fActive = false;
    if (fImpl) {
        fImpl->CloseSettingsPanel(false);
        fImpl->Shutdown();
    }
}
