# OpenXR PCVR

On Windows, the optional OpenXR client renders stereo views on a compatible
headset using D3D11. The desktop window uses Plasma's D3D9 renderer. The PCVR
path uses OpenXR 1.0 and has been tested with the Steam Frame through SteamVR.

## Build

With the Visual Studio 2022 C++ workload installed, configure Plasma with
vcpkg and the OpenXR feature enabled:

```powershell
cmake -S . -B build-openxr -G "Visual Studio 17 2022" -A x64 `
    -DUSE_VCPKG=ON `
    -DVCPKG_MANIFEST_FEATURES=openxr `
    -DPLASMA_BUILD_OPENXR_CLIENT=ON
cmake --build build-openxr --target plClient --config Release
```

## Run

Use the built client and its matching scripts in a Windows game install with
the game data and a configured shard. Connect the headset to the PC and make
sure SteamVR is the active OpenXR runtime when using the Steam Frame.

Set both variables in the PowerShell session that launches the client:

```powershell
$env:PLASMA_OPENXR_INPUT = "1"
$env:PLASMA_OPENXR_RENDER = "1"
.\plClient.exe
```

After entering the game, open **Options → VR Settings** to adjust turning,
head-directed movement, seated height, the pointer hand, mini-KI size, and
camera comfort settings. The client log records stereo submissions with
separate draw counts for the left and right eyes.
