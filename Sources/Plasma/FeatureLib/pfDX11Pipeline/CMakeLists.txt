set(wave_shaders
    vs_WaveFixedFin7 vs_WaveRip7 vs_ShoreLeave7
    vs_WaveDec1Lay_7 vs_WaveDec2Lay11_7 vs_WaveDec2Lay12_7 vs_WaveDecEnv_7
    vs_CompCosines vs_BiasNormals vs_WaveGraph2
    ps_WaveFixed ps_WaveRip ps_ShoreLeave6 ps_WaveDecEnv
    ps_CbaseAbase ps_CalphaAbase ps_CalphaAMult ps_CalphaAadd
    ps_CaddAbase ps_CaddAMult ps_CaddAAdd ps_CmultAbase ps_CmultAMult ps_CmultAAdd
    ps_MoreCosines ps_BiasNormals ps_WaveGraph
)
list(TRANSFORM wave_shaders PREPEND "${PLASMA_SOURCE_ROOT}/PubUtilLib/plSurface/ShaderSrc/")
list(TRANSFORM wave_shaders APPEND ".inl")
set(wave_header "${CMAKE_CURRENT_BINARY_DIR}/WaveShaders.generated.h")
set(wave_generator "${CMAKE_CURRENT_SOURCE_DIR}/GenerateWaveShaders.py")
if(CMAKE_VERSION VERSION_GREATER_EQUAL 4.0 AND CMAKE_CROSSCOMPILING)
    set(Python3_ARTIFACTS_PREFIX "_HOST")
    find_package(Python3 3.8 REQUIRED COMPONENTS Interpreter)
    set(wave_python "${Python3_HOST_EXECUTABLE}")
else()
    set(wave_python "${Python3_EXECUTABLE}")
endif()
add_custom_command(OUTPUT "${wave_header}"
    COMMAND "${wave_python}" "${wave_generator}" "${wave_header}" ${wave_shaders}
    DEPENDS "${wave_generator}" ${wave_shaders}
    VERBATIM
)
plasma_library(pfDX11Pipeline
    FOLDER FeatureLib
    SOURCES plDX11Pipeline.cpp plDX11Pipeline.h "${wave_header}"
)
target_include_directories(pfDX11Pipeline PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(pfDX11Pipeline
    PUBLIC plPipeline
    PRIVATE plAvatar plDrawable plGImage plGLight plSurface d3d11 d3dcompiler
)
